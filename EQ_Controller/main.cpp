#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <curl/curl.h>
#include <json-c/json.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

using namespace std::chrono_literals;
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
using Words = std::array<int32_t, 5>;
using Filters = std::array<Words, 3>;
constexpr double q31 = 2147483648.0;

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error(message); }

Json parse(const std::string& data) {
    const std::unique_ptr<json_tokener, decltype(&json_tokener_free)>
        tok(json_tokener_new(), json_tokener_free);
    if (!tok) fail("Cannot allocate JSON parser");
    json_tokener_set_flags(tok.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    Json result(json_tokener_parse_ex(tok.get(), data.c_str(), data.size() + 1), json_object_put);
    if (!result || json_tokener_get_error(tok.get()) != json_tokener_success)
        fail("Invalid JSON");
    return result;
}

json_object* field(json_object* obj, const char* key) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(obj, key, &value) || !value)
        fail(std::string("Missing JSON field ") + key);
    return value;
}

double number(json_object* obj, const char* key, double low, double high) {
    auto* value = field(obj, key);
    const auto type = json_object_get_type(value);
    if (type != json_type_int && type != json_type_double) fail(std::string("Expected number for ") + key);
    const double result = json_object_get_double(value);
    if (!std::isfinite(result) || result < low || result > high)
        fail(std::string("Out of range: ") + key);
    return result;
}

Filters design(json_object* preset, int rate) {
    auto* bands = field(preset, "bands");
    if (!json_object_is_type(bands, json_type_array) || json_object_array_length(bands) > 3)
        fail("Expected an array of up to three bands");
    Filters filters;
    filters.fill({INT32_MAX, 0, 0, 0, 0});
    for (size_t i = 0; i < json_object_array_length(bands); ++i) {
        auto* band = json_object_array_get_idx(bands, i);
        const double hz = number(band, "hz", 30, 18000);
        const double db = number(band, "db", -12, 6);
        const double q = number(band, "q", 0.2, 8);
        if (db == 0) continue;

        // RBJ peaking EQ. Scale the numerator for positive gain to retain headroom.
        const double w = 2 * std::numbers::pi * hz / rate;
        const double a = std::pow(10, db / 40);
        const double alpha = std::sin(w) / (2 * q);
        const double a0 = 1 + alpha / a;
        const double scale = std::pow(10, -std::max(db, 0.0) / 20) / a0;
        const std::array coefficients{(1 + alpha * a) * scale, -std::cos(w) * scale,
            (1 - alpha * a) * scale, std::cos(w) / a0, (alpha / a - 1) / a0};
        for (size_t j = 0; j < coefficients.size(); ++j) {
            const auto fixed = std::llround(coefficients[j] * q31);
            if (fixed < INT32_MIN || fixed > INT32_MAX) fail("Coefficient exceeds DAC Q31 range");
            filters[i][j] = static_cast<int32_t>(fixed);
        }
        const double a1 = -2.0 * filters[i][3] / q31;
        const double a2 = -filters[i][4] / q31;
        if (std::abs(a2) >= 1 || 1 + a1 + a2 <= 0 || 1 - a1 + a2 <= 0)
            fail("Quantized filter is unstable");
    }
    return filters;
}

void preview(const Filters& filters, int rate) {
    std::cout << "Estimated DAC EQ response at " << rate << " Hz\n";
    for (int hz : {40, 80, 160, 315, 630, 1250, 2500, 5000, 10000, 16000}) {
        const auto z = std::polar(1.0, -2 * std::numbers::pi * hz / rate);
        double gain = 0;
        for (const auto& w : filters) {
            const auto numerator = w[0] / q31 + (2.0 * w[1] / q31) * z + (w[2] / q31) * z * z;
            const auto denominator = 1.0 - (2.0 * w[3] / q31) * z - (w[4] / q31) * z * z;
            gain += 20 * std::log10(std::abs(numerator / denominator));
        }
        if (std::abs(gain) < 0.005) gain = 0;
        std::cout << std::setw(5) << hz << " Hz  " << std::fixed << std::setprecision(2) << gain << " dB\n";
    }
}

size_t receive(char* data, size_t size, size_t count, void* context) {
    auto& response = *static_cast<std::string*>(context);
    const size_t bytes = size * count;
    if (bytes > 1024 * 1024 - response.size()) return 0;
    try { response.append(data, bytes); } catch (...) { return 0; }
    return bytes;
}

Json suggest(const std::string& model, const std::string& request) {
    auto body = parse(R"({
      "temperature":0.2, "max_tokens":1536,
      "messages":[{"role":"system","content":"Translate the listener's request to stereo parametric EQ. Return up to three peaking filters using hz (30 to 18000), db (-12 to 6), and q (0.2 to 8). Use moderate gains and broad Q for tonal edits. Return an empty bands array for flat. The controller adds digital headroom for boosts."},
                  {"role":"user","content":""}],
      "response_format":{"type":"json_schema","json_schema":{"name":"eq_preset","strict":true,
        "schema":{"type":"object","additionalProperties":false,"required":["bands"],"properties":{
          "bands":{"type":"array","maxItems":3,"items":{"type":"object","additionalProperties":false,
            "required":["hz","db","q"],"properties":{"hz":{"type":"number"},"db":{"type":"number"},"q":{"type":"number"}}}}
        }}}}
    })");
    json_object_object_add(body.get(), "model", json_object_new_string(model.c_str()));
    auto* user = json_object_array_get_idx(field(body.get(), "messages"), 1);
    json_object_object_add(user, "content", json_object_new_string(request.c_str()));

    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) fail("Cannot initialize HTTP client");
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>
        headers(curl_slist_append(nullptr, "Content-Type: application/json"), curl_slist_free_all);
    if (!headers) fail("Cannot allocate HTTP headers");
    std::string response;
    curl_easy_setopt(curl.get(), CURLOPT_URL, "http://127.0.0.1:1234/v1/chat/completions");
    curl_easy_setopt(curl.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 180L);
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, json_object_to_json_string_ext(body.get(), JSON_C_TO_STRING_PLAIN));
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    const auto result = curl_easy_perform(curl.get());
    if (result != CURLE_OK) fail(std::string("LM Studio on localhost:1234: ") + curl_easy_strerror(result));
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status != 200) fail("LM Studio HTTP " + std::to_string(status) + ": " + response.substr(0, 512));
    auto reply = parse(response);
    auto* choice = json_object_array_get_idx(field(reply.get(), "choices"), 0);
    auto* reason = field(choice, "finish_reason");
    if (std::string_view(json_object_get_string(reason)) != "stop") fail("Model did not complete its preset");
    auto* content = field(field(choice, "message"), "content");
    if (!json_object_is_type(content, json_type_string)) fail("Expected text from model");
    return parse(json_object_get_string(content));
}

class Serial {
    int fd_ = -1;
    std::string pending_;

public:
    explicit Serial(const char* path) {
        fd_ = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd_ < 0) fail(std::string("Cannot open ") + path);
        termios settings{};
        int dtr = TIOCM_DTR;
        if (ioctl(fd_, TIOCEXCL) < 0 || tcgetattr(fd_, &settings) < 0) {
            close(fd_);
            fail("Cannot lock or configure serial port");
        }
        cfmakeraw(&settings);
        settings.c_cflag |= CLOCAL | CREAD;
        cfsetspeed(&settings, B115200);
        if (tcsetattr(fd_, TCSANOW, &settings) < 0 || ioctl(fd_, TIOCMBIS, &dtr) < 0) {
            close(fd_);
            fail("Cannot set serial parameters or assert DTR");
        }
        tcflush(fd_, TCIOFLUSH);
    }

    Serial(const Serial&) = delete;
    Serial& operator=(const Serial&) = delete;
    ~Serial() { close(fd_); }

    std::string command(std::string request, std::string_view prefix) {
        request += '\n';
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        size_t sent = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd port{fd_, sent < request.size() ? short(POLLOUT) : short(POLLIN), 0};
            const int ready = poll(&port, 1, 50);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0 || (port.revents & (POLLERR | POLLNVAL | POLLHUP)))
                fail("Serial connection closed");
            if (port.revents & POLLOUT) {
                const auto n = write(fd_, request.data() + sent, request.size() - sent);
                if (n > 0) sent += n;
                else if (n < 0 && errno != EAGAIN && errno != EINTR) fail("Serial write failed");
            }
            if (port.revents & POLLIN) {
                char buffer[1024];
                const auto n = read(fd_, buffer, sizeof buffer);
                if (n < 0 && errno != EAGAIN && errno != EINTR) fail("Serial read failed");
                if (n > 0) pending_.append(buffer, n);
                for (auto end = pending_.find('\n'); end != std::string::npos; end = pending_.find('\n')) {
                    auto line = pending_.substr(0, end);
                    pending_.erase(0, end + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.starts_with("ERR")) fail(line);
                    if (line.starts_with(prefix)) return line;
                }
                if (pending_.size() > 4096) fail("Serial response exceeded line limit");
            }
        }
        fail("Timed out waiting for USB serial response to " + request.substr(0, request.size() - 1));
    }

    int read_reg(int page, int addr) {
        char request[48], prefix[48];
        std::snprintf(request, sizeof request, "tad read %d %d", page, addr);
        std::snprintf(prefix, sizeof prefix, "OK tad page=0x%02x reg=0x%02x val=0x", page, addr);
        const auto line = command(request, prefix);
        auto hex = std::string_view(line).substr(std::char_traits<char>::length(prefix));
        int value = 0;
        const auto decoded = std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
        if (hex.size() != 2 || decoded.ec != std::errc{} || decoded.ptr != hex.data() + hex.size())
            fail("Invalid DAC register readback");
        return value;
    }

    void write_reg(int page, int addr, int value) {
        char request[48], reply[64];
        std::snprintf(request, sizeof request, "tad write %d %d %d", page, addr, value);
        std::snprintf(reply, sizeof reply, "OK tad page=0x%02x reg=0x%02x val=0x%02x", page, addr, value);
        command(request, reply);
        // Protocol 1 acknowledges even when the underlying I2C write fails.
        if (read_reg(page, addr) != value) fail("DAC register write did not verify");
    }
};

void identify(Serial& board) {
    const auto id = board.command("id", "OK id product=ioAmp200W ");
    if (!id.contains(" proto=1 ") || !id.contains(" tad5112=raw-reg "))
        fail("Expected ioAmp200W raw-register protocol 1");
}

int rate_from(const std::string& status) {
    if (status.contains(" rate_hz=48000 ")) return 48000;
    if (status.contains(" rate_hz=44100 ")) return 44100;
    fail("Unsupported board sample rate");
}

void require_idle(Serial& board, int rate) {
    const auto status = board.command("status", "STATUS ");
    if (rate_from(status) != rate) fail("USB audio sample rate changed");
    if (!status.contains(" audio=idle ") || !status.contains(" bench=0 ") || !status.contains(" amp=off "))
        fail("Apply requires the production board with USB audio idle and the amp off");
    if (!board.command("amp status", "AMP_PWR: ").starts_with("AMP_PWR: gpio=LOW mode=manual "))
        fail("Run eqctl amp-off PORT to hold the amp off during programming");
}

void apply(Serial& board, const Filters& filters, int rate) {
    require_idle(board, rate);
    if (board.read_reg(0, 0x76) != 0x0c) fail("Expected stereo DAC channels 1 and 2 only");

    struct Register { int page, addr, value, previous; };
    std::vector<Register> writes;
    // TI register summary and SLAAEH6 use pages 15/16. SLASFC0A table 6-18 is offset by one.
    for (size_t stage = 0; stage < filters.size(); ++stage) {
        for (int channel = 0; channel < 2; ++channel) {
            const int slot = static_cast<int>(stage) * 4 + channel;
            const int page = 15 + slot / 6;
            int addr = 8 + (slot % 6) * 20;
            for (auto word : filters[stage]) {
                for (int shift : {24, 16, 8, 0}) {
                    const int byte = (static_cast<uint32_t>(word) >> shift) & 0xff;
                    writes.push_back({page, addr, byte, board.read_reg(page, addr)});
                    ++addr;
                }
            }
        }
    }

    const int config = board.read_reg(0, 0x73);
    const int power = board.read_reg(0, 0x78);
    require_idle(board, rate);
    try {
        board.write_reg(0, 0x78, power & ~0x40);
        std::this_thread::sleep_for(50ms);
        for (const auto& reg : writes) {
            if (reg.value != reg.previous) board.write_reg(reg.page, reg.addr, reg.value);
        }
        board.write_reg(0, 0x73, (config & ~0x0c) | 0x0c);
        require_idle(board, rate);
        board.write_reg(0, 0x78, power);
    } catch (const std::exception& error) {
        try {
            board.write_reg(0, 0x78, power & ~0x40);
            std::this_thread::sleep_for(50ms);
            for (const auto& reg : writes) {
                if (reg.value != reg.previous) board.write_reg(reg.page, reg.addr, reg.previous);
            }
            board.write_reg(0, 0x73, config);
            board.write_reg(0, 0x78, power);
        } catch (...) {
            fail(std::string(error.what()) + ". Rollback failed. Keep the amplifier off and reboot the board.");
        }
        fail(std::string(error.what()) + ". Previous DAC settings restored.");
    }
}

Json load(const std::string& path) {
    std::ifstream file;
    if (path != "-") {
        file.open(path, std::ios::binary);
        if (!file) fail("Cannot open preset " + path);
    }
    auto& in = path == "-" ? std::cin : file;
    std::string data;
    char byte;
    while (in.get(byte)) {
        if (data.size() == 65536) fail("Preset exceeds 64 KiB");
        data += byte;
    }
    if (in.bad()) fail("Cannot read preset");
    return parse(data);
}

int main(int argc, char** argv) try {
    const std::string_view command = argc > 1 ? argv[1] : "help";
    if (command == "ports" && argc == 2) {
        for (const auto& entry : std::filesystem::directory_iterator("/dev")) {
            if (entry.path().filename().string().starts_with("cu.usbmodem"))
                std::cout << entry.path().string() << '\n';
        }
    } else if ((command == "suggest" && argc == 4) || (command == "validate" && argc == 3)) {
        auto preset = command == "validate" ? load(argv[2]) : suggest(argv[2], argv[3]);
        design(preset.get(), 48000);
        design(preset.get(), 44100);
        std::cout << json_object_to_json_string_ext(preset.get(), JSON_C_TO_STRING_PRETTY) << '\n';
    } else if (command == "preview" && argc == 4) {
        const std::string_view arg = argv[2];
        if (arg != "48000" && arg != "44100") fail("Use 44100 or 48000 Hz");
        const int rate = arg == "48000" ? 48000 : 44100;
        const auto preset = load(argv[3]);
        preview(design(preset.get(), rate), rate);
    } else if (command == "status" && argc == 3) {
        Serial board(argv[2]);
        identify(board);
        std::cout << board.command("status", "STATUS ") << '\n';
        std::cout << board.command("amp status", "AMP_PWR: ") << '\n';
    } else if ((command == "apply" && argc == 4) || (command == "tune" && argc == 5)) {
        const auto preset = command == "apply" ? load(argv[3]) : suggest(argv[3], argv[4]);
        design(preset.get(), 48000);
        Serial board(argv[2]);
        identify(board);
        const int rate = rate_from(board.command("status", "STATUS "));
        const auto filters = design(preset.get(), rate);
        preview(filters, rate);
        apply(board, filters, rate);
        std::cout << "Stereo EQ programmed and verified. Run eqctl amp-auto PORT when ready to resume playback.\n";
    } else if (command == "amp-off" && argc == 3) {
        Serial board(argv[2]);
        identify(board);
        std::cout << board.command("amp off", "AMP_PWR: ") << '\n';
    } else if (command == "amp-auto" && argc == 3) {
        Serial board(argv[2]);
        identify(board);
        std::cout << board.command("amp auto", "AMP_PWR: ") << '\n';
    } else {
        std::cout << "eqctl ports\n"
                     "eqctl status PORT\n"
                     "eqctl suggest MODEL \"sound you want\"\n"
                     "eqctl preview RATE PRESET.json\n"
                     "eqctl apply PORT PRESET.json\n"
                     "eqctl tune PORT MODEL \"sound you want\"\n"
                     "eqctl amp-off PORT\n"
                     "eqctl amp-auto PORT\n"
                     "Use - as the preset path to read JSON from stdin.\n";
        return command == "help" || command == "--help" ? 0 : 2;
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << "eqctl: " << error.what() << '\n';
    return 1;
}
