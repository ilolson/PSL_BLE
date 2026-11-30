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
#include <sstream>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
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

double response_db(const Filters& filters, int rate, int hz) {
    const auto z = std::polar(1.0, -2 * std::numbers::pi * hz / rate);
    double gain = 0;
    for (const auto& w : filters) {
        const auto numerator = w[0] / q31 + (2.0 * w[1] / q31) * z + (w[2] / q31) * z * z;
        const auto denominator = 1.0 - (2.0 * w[3] / q31) * z - (w[4] / q31) * z * z;
        gain += 20 * std::log10(std::abs(numerator / denominator));
    }
    return std::abs(gain) < 0.005 ? 0 : gain;
}

void preview(const Filters& filters, int rate) {
    std::cout << "Estimated DAC EQ response at " << rate << " Hz\n";
    for (int hz : {40, 80, 160, 315, 630, 1250, 2500, 5000, 10000, 16000}) {
        const double gain = response_db(filters, rate, hz);
        std::cout << std::setw(5) << hz << " Hz  " << std::fixed << std::setprecision(2)
                  << std::setw(7) << gain << " dB  " << std::string(std::min(30, int(std::round(std::abs(gain)))), gain < 0 ? '-' : '+') << '\n';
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

    bool ready(short events) const {
        pollfd port{fd_, events, 0};
        const int result = poll(&port, 1, 50);
        if (result < 0 && errno == EINTR) return false;
        if (result < 0 || (port.revents & (POLLERR | POLLNVAL | POLLHUP)))
            fail("Serial connection closed");
        return (port.revents & events) != 0;
    }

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

    std::string read_line(std::chrono::steady_clock::time_point deadline) {
        while (std::chrono::steady_clock::now() < deadline) {
            const auto end = pending_.find('\n');
            if (end != std::string::npos) {
                auto line = pending_.substr(0, end);
                pending_.erase(0, end + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return line;
            }
            if (pending_.size() > 4096) fail("Serial response exceeded line limit");
            if (!ready(POLLIN)) continue;
            char buffer[1024];
            const auto n = read(fd_, buffer, sizeof buffer);
            if (n < 0 && errno != EAGAIN && errno != EINTR) fail("Serial read failed");
            if (n > 0) pending_.append(buffer, n);
        }
        fail("Timed out waiting for USB serial data");
    }

    std::string command(std::string request, std::string_view prefix) {
        request += '\n';
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        size_t sent = 0;
        while (sent < request.size()) {
            if (std::chrono::steady_clock::now() >= deadline) fail("Timed out writing USB serial command");
            if (!ready(POLLOUT)) continue;
            const auto n = write(fd_, request.data() + sent, request.size() - sent);
            if (n > 0) sent += n;
            else if (n < 0 && errno != EAGAIN && errno != EINTR) fail("Serial write failed");
        }
        while (true) {
            auto line = read_line(deadline);
            if (line.starts_with("ERR")) fail(line);
            if (line.starts_with(prefix)) return line;
        }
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

std::vector<std::string> ports() {
    std::vector<std::string> paths;
    for (const auto& entry : std::filesystem::directory_iterator("/dev")) {
        if (entry.path().filename().string().starts_with("cu.usbmodem"))
            paths.push_back(entry.path().string());
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

uint64_t usb_device_id(const std::string& path) {
    auto matching = IOServiceMatching(kIOSerialBSDServiceValue);
    if (!matching) return 0;
    auto value = CFStringCreateWithCString(nullptr, path.c_str(), kCFStringEncodingUTF8);
    if (!value) {
        CFRelease(matching);
        return 0;
    }
    io_iterator_t services = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &services) != KERN_SUCCESS) {
        CFRelease(value);
        return 0;
    }
    auto entry = IOIteratorNext(services);
    while (entry) {
        auto callout = IORegistryEntryCreateCFProperty(entry, CFSTR(kIOCalloutDeviceKey),
                                                       kCFAllocatorDefault, 0);
        const bool matches = callout && CFEqual(callout, value);
        if (callout) CFRelease(callout);
        if (matches) break;
        IOObjectRelease(entry);
        entry = IOIteratorNext(services);
    }
    IOObjectRelease(services);
    CFRelease(value);

    while (entry) {
        if (IOObjectConformsTo(entry, "IOUSBHostDevice") || IOObjectConformsTo(entry, "IOUSBDevice")) {
            uint64_t id = 0;
            IORegistryEntryGetRegistryEntryID(entry, &id);
            IOObjectRelease(entry);
            return id;
        }
        io_registry_entry_t parent = 0;
        const auto status = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        if (status != KERN_SUCCESS) break;
        entry = parent;
    }
    return 0;
}

struct Board {
    std::string port;
    int rate;
    uint64_t usb_id;
};

std::string prompt(std::string_view label) {
    std::cout << label << std::flush;
    std::string input;
    if (!std::getline(std::cin, input)) return "q";
    return input;
}

std::vector<Board> select_boards() {
    std::vector<Board> found;
    std::set<uint64_t> discovered;
    for (const auto& path : ports()) {
        const auto usb_id = usb_device_id(path);
        if (usb_id && discovered.contains(usb_id)) continue;
        try {
            Serial board(path.c_str());
            identify(board);
            const auto status = board.command("status", "STATUS ");
            if (!status.contains(" bench=0 ")) fail("Bench firmware");
            found.push_back({path, rate_from(status), usb_id});
            if (usb_id) discovered.insert(usb_id);
            std::cout << "  " << found.size() << "  " << path << "  " << found.back().rate << " Hz\n";
        } catch (const std::exception& error) {
            std::cout << "  " << path << "  " << error.what() << '\n';
        }
    }
    if (found.empty()) {
        std::cout << "No compatible ioAmp200W boards found. Connect via USB and close other serial apps.\n";
        return {};
    }
    const auto input = prompt("Select board numbers separated by spaces, all, or Enter to cancel: ");
    if (input == "all") return found;
    std::istringstream selections(input);
    std::vector<Board> selected;
    std::string token;
    while (selections >> token) {
        size_t index = 0;
        const auto result = std::from_chars(token.data(), token.data() + token.size(), index);
        if (result.ec != std::errc{} || result.ptr != token.data() + token.size()
            || index < 1 || index > found.size()) fail("Invalid board number");
        const auto& board = found[index - 1];
        if (std::none_of(selected.begin(), selected.end(),
                         [&](const Board& existing) { return existing.port == board.port; }))
            selected.push_back(board);
    }
    return selected;
}

enum class Mode { Default = 1, Voltage, Current, Power, Mic };
constexpr std::array match_hz{125, 630, 2500};
using Levels = std::array<double, match_hz.size()>;

void require_same_device(const Board& device) {
    if (device.usb_id && usb_device_id(device.port) != device.usb_id)
        fail(device.port + " was disconnected. Rescan and select boards again.");
}

double telemetry_db(const Board& device, Mode mode) {
    require_same_device(device);
    Serial board(device.port.c_str());
    identify(board);
    const auto status = board.command("status", "STATUS ");
    if (!status.contains(" audio=streaming ") || !status.contains(" amp=on "))
        fail("Start the test tone on the selected board with its amplifier enabled");
    if (rate_from(status) != device.rate) fail("Sample rate changed. Rescan the boards.");
    std::array<double, 3> values{};
    size_t accepted = 0;
    const auto deadline = std::chrono::steady_clock::now() + 6s;
    while (accepted < values.size()) {
        std::string line;
        try {
            line = board.read_line(deadline);
        } catch (const std::exception& error) {
            fail(std::string(error.what()) + ". Expected three complete streaming speaker telemetry reports.");
        }
        if (!line.starts_with("USB:mounted AUDIO:streaming/")) continue;
        const auto speaker = line.find(" | SPK: ");
        const auto flags = line.find(" | CLIP: ");
        if (speaker == std::string::npos || flags == std::string::npos) continue;
        double amps, volts, watts;
        int clip, vsat, isat;
        if (std::sscanf(line.c_str() + speaker, " | SPK: %lf A RMS | %lf V RMS | REAL:%lf W",
                        &amps, &volts, &watts) != 3
            || std::sscanf(line.c_str() + flags, " | CLIP: %d | VSAT: %d | ISAT: %d",
                           &clip, &vsat, &isat) != 3) continue;
        if (clip || vsat || isat) fail("Clipping or ADC saturation. Lower playback level and retry.");
        const double value = mode == Mode::Voltage ? volts : mode == Mode::Current ? amps : watts;
        if (!std::isfinite(value) || value <= 0.001) fail("Measurement is below the usable telemetry range");
        values[accepted++] = value;
    }
    std::sort(values.begin(), values.end());
    if (values.back() > values.front() * 1.25) fail("Measurement varies. Hold a steady test tone and retry.");
    return (mode == Mode::Power ? 10 : 20) * std::log10(values[1]);
}

std::string select_mic() {
    const auto source = prompt("Microphone source [1 MacBook mic, 2 external mic, Enter cancel]: ");
    if (source.empty() || source == "q") return {};
    if (source != "1" && source != "2") fail("Invalid microphone source");
    if (std::system("command -v ffmpeg >/dev/null") != 0)
        fail("Microphone capture requires ffmpeg with AVFoundation support");
    std::cout << "Available audio inputs (choose from the audio section)\n" << std::flush;
    // AVFoundation lists devices on stderr and then exits with an input error.
    std::system("ffmpeg -hide_banner -f avfoundation -list_devices true -i '' 2>&1");
    auto index = prompt(source == "1" ? "MacBook microphone index: " : "External microphone index: ");
    if (index.empty() || index == "q") return {};
    if (index.size() > 4 || index.find_first_not_of("0123456789") != std::string::npos)
        fail("Enter the numeric audio input index");
    return index;
}

double microphone_db(const std::string& index) {
    // The input index is validated as decimal digits before building this command.
    const std::string command = "ffmpeg -nostdin -hide_banner -f avfoundation -i ':" + index
        + "' -t 3 -af astats -f null - 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) fail("Cannot launch microphone capture");
    char line[1024];
    double rms = -INFINITY, peak = -INFINITY;
    std::string error;
    while (fgets(line, sizeof line, pipe)) {
        std::string_view text(line);
        if (const auto pos = text.find("RMS level dB: "); pos != text.npos)
            std::sscanf(line + pos, "RMS level dB: %lf", &rms);
        if (const auto pos = text.find("Peak level dB: "); pos != text.npos)
            std::sscanf(line + pos, "Peak level dB: %lf", &peak);
        if (text.contains("Error") || text.contains("denied")) error = line;
    }
    if (pclose(pipe) != 0)
        fail("Microphone capture failed. Check its index and Terminal microphone permission. " + error);
    if (!std::isfinite(rms) || rms < -65) fail("Microphone signal is too quiet");
    if (!std::isfinite(peak) || peak >= -0.5) fail("Microphone signal is too loud");
    return rms;
}

std::vector<Levels> measure(const std::vector<Board>& selected, Mode mode, const std::string& mic) {
    std::vector<Levels> result;
    for (const auto& device : selected) {
        require_same_device(device);
        std::cout << "\nRoute playback to " << device.port << " only.\n";
        Levels measured{};
        for (size_t band = 0; band < match_hz.size(); ++band) {
            const auto hz = std::to_string(match_hz[band]);
            while (true) {
                const auto input = prompt("Play a steady " + hz + " Hz tone, then Enter to capture (q cancels): ");
                if (input == "q") return {};
                if (!input.empty()) continue;
                try {
                    measured[band] = mode == Mode::Mic ? microphone_db(mic) : telemetry_db(device, mode);
                    std::cout << std::fixed << std::setprecision(2) << measured[band] << " dB\n";
                    break;
                } catch (const std::exception& error) {
                    std::cout << error.what() << '\n';
                }
            }
        }
        result.push_back(measured);
    }
    return result;
}

Filters matching_filters(const Levels& measured, const Levels& target, int rate) {
    auto preset = parse(R"({"bands":[]})");
    auto* bands = field(preset.get(), "bands");
    for (int hz : match_hz) {
        auto band = parse(R"({"hz":0,"db":0.0,"q":1})");
        json_object_set_int(field(band.get(), "hz"), hz);
        json_object_array_add(bands, band.release());
    }
    Levels gains{};
    auto best = design(preset.get(), rate);
    auto loss = [&](const Filters& filters) {
        double sum = 0;
        for (size_t i = 0; i < match_hz.size(); ++i) {
            const double diff = measured[i] + response_db(filters, rate, match_hz[i]) - target[i];
            sum += diff * diff;
        }
        return sum;
    };
    double best_loss = loss(best);
    for (double step : {4.0, 2.0, 1.0, 0.5, 0.25}) {
        for (int pass = 0; pass < 4; ++pass) {
            for (size_t i = 0; i < match_hz.size(); ++i) {
                auto* gain = field(json_object_array_get_idx(bands, i), "db");
                const double original = gains[i];
                for (double direction : {-1.0, 1.0}) {
                    const double trial = std::clamp(original + direction * step, -12.0, 0.0);
                    json_object_set_double(gain, trial);
                    const auto candidate = design(preset.get(), rate);
                    const double score = loss(candidate);
                    if (score < best_loss) {
                        best = candidate;
                        best_loss = score;
                        gains[i] = trial;
                    }
                }
                json_object_set_double(gain, gains[i]);
            }
        }
    }
    return best;
}

void show_match(const Levels& measured, const Levels& target, const Filters& filters, int rate) {
    std::cout << "     Hz   Measured     Target  Predicted (dB)\n";
    for (size_t i = 0; i < match_hz.size(); ++i)
        std::cout << std::fixed << std::setprecision(2)
                  << std::setw(7) << match_hz[i] << std::setw(11) << measured[i]
                  << std::setw(11) << target[i]
                  << std::setw(11) << measured[i] + response_db(filters, rate, match_hz[i]) << '\n';
}

bool program_boards(const std::vector<Board>& devices, const std::vector<Filters>& filters) {
    if (prompt("Stop playback on every selected board. Type apply to program: ") != "apply") return false;

    // Check every board before the first write and hold the serial ports through programming.
    std::vector<std::unique_ptr<Serial>> connections;
    std::vector<std::string> restore;
    for (const auto& device : devices) {
        require_same_device(device);
        auto connection = std::make_unique<Serial>(device.port.c_str());
        identify(*connection);
        const auto status = connection->command("status", "STATUS ");
        if (!status.contains(" audio=idle ") || !status.contains(" bench=0 ")
            || rate_from(status) != device.rate)
            fail(device.port + " must be idle at the previewed sample rate");
        const auto amp = connection->command("amp status", "AMP_PWR: ");
        restore.push_back(amp.contains(" mode=auto ") ? "amp auto"
                         : amp.contains(" gpio=HIGH ") ? "amp on" : "amp off");
        connections.push_back(std::move(connection));
    }
    bool success = true;
    for (size_t i = 0; i < devices.size(); ++i) {
        auto& board = *connections[i];
        try {
            const auto amp = board.command("amp off", "AMP_PWR: ");
            if (!amp.starts_with("AMP_PWR: gpio=LOW mode=manual ")) fail("Could not hold amplifier off");
            apply(board, filters[i], devices[i].rate);
            board.command(restore[i], "AMP_PWR: ");
            std::cout << devices[i].port << "  EQ programmed and verified\n";
        } catch (const std::exception& error) {
            success = false;
            std::cout << devices[i].port << "  " << error.what()
                      << "\nCheck amplifier status before resuming playback.\n";
        }
    }
    return success;
}

Json choose_preset() {
    const auto path = prompt("Preset JSON path [Enter for flat, q cancels]: ");
    if (path == "q") return Json(nullptr, json_object_put);
    if (path.empty()) return parse(R"({"bands":[]})");
    return load(path == "-" ? "./-" : path);
}

void run_mode(const std::vector<Board>& devices, Mode mode) {
    std::vector<Filters> filters;
    std::vector<Levels> measured;
    Levels target{};
    std::string mic;
    if (mode == Mode::Default) {
        const auto preset = choose_preset();
        if (!preset) return;
        for (const auto& device : devices) filters.push_back(design(preset.get(), device.rate));
    } else {
        if (mode == Mode::Mic) {
            mic = select_mic();
            if (mic.empty()) return;
            std::cout << "Use the same microphone position and input gain for all captures.\n";
        }
        std::cout << "Start with flat EQ on each board. Use equal-level sine tones at a low, fixed playback level.\n"
                     "Generate tones with eqctl test-tone HZ > tone.wav and play them in a second terminal.\n";
        std::cout << (devices.size() == 1
            ? "Target: the quietest measured band across the three test frequencies.\n"
            : "Target: the lowest measured board at each test frequency.\n");
        measured = measure(devices, mode, mic);
        if (measured.empty()) return;
        if (devices.size() == 1) {
            target.fill(*std::min_element(measured[0].begin(), measured[0].end()));
        } else {
            target = measured.front();
            for (const auto& levels : measured)
                for (size_t i = 0; i < target.size(); ++i) target[i] = std::min(target[i], levels[i]);
        }
        for (size_t i = 0; i < devices.size(); ++i)
            filters.push_back(matching_filters(measured[i], target, devices[i].rate));
    }

    for (size_t i = 0; i < devices.size(); ++i) {
        std::cout << '\n' << devices[i].port << '\n';
        if (!measured.empty()) show_match(measured[i], target, filters[i], devices[i].rate);
        preview(filters[i], devices[i].rate);
    }
    if (!program_boards(devices, filters) || measured.empty()) return;
    if (prompt("Type measure to check the applied result with the same test tones: ") != "measure") return;
    const auto after = measure(devices, mode, mic);
    for (size_t i = 0; i < after.size(); ++i) {
        std::cout << '\n' << devices[i].port << "  Measured EQ effect\n";
        for (size_t band = 0; band < match_hz.size(); ++band)
            std::cout << std::setw(5) << match_hz[band] << " Hz  " << std::fixed << std::setprecision(2)
                      << after[i][band] - measured[i][band] << " dB change,  "
                      << after[i][band] - target[band] << " dB from target\n";
    }
}

void write_tone(int hz) {
    if (std::find(match_hz.begin(), match_hz.end(), hz) == match_hz.end())
        fail("Use 125, 630, or 2500 Hz");
    constexpr int rate = 48000;
    constexpr int frames = rate * 30;
    constexpr int fade = rate / 10;
    auto little_endian = [](uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i)
            std::cout.put(static_cast<char>((value >> (8 * i)) & 0xff));
    };
    std::cout << "RIFF";
    little_endian(36 + frames * 4, 4);
    std::cout << "WAVEfmt ";
    little_endian(16, 4);        // PCM header length
    little_endian(1, 2);         // PCM
    little_endian(2, 2);         // stereo
    little_endian(rate, 4);
    little_endian(rate * 4, 4);
    little_endian(4, 2);         // bytes per stereo frame
    little_endian(16, 2);        // bits per sample
    std::cout << "data";
    little_endian(frames * 4, 4);
    for (int i = 0; i < frames; ++i) {
        const double envelope = std::min({1.0, double(i) / fade, double(frames - 1 - i) / fade});
        const auto value = static_cast<int16_t>(1036 * envelope * std::sin(2 * std::numbers::pi * hz * i / rate));
        little_endian(static_cast<uint16_t>(value), 2);
        little_endian(static_cast<uint16_t>(value), 2);
    }
    std::cout.flush();
    if (!std::cout) fail("Could not write test tone WAV");
}

void session() {
    std::cout << "ioAmp200W EQ Controller\n";
    std::vector<Board> selected;
    bool scan = true;
    while (true) {
        try {
            if (scan) {
                scan = false;
                selected = select_boards();
            }
            std::cout << "\n" << selected.size() << " board(s) selected\n";
            for (const auto& board : selected) std::cout << "  " << board.port << '\n';
            std::cout << "\n  1  Default / preset        2  Voltage matched\n"
                         "  3  Current matched         4  Real power matched\n"
                         "  5  Microphone matched      r  Rescan and select boards\n"
                         "  q  Quit\n";
            const auto choice = prompt("Mode: ");
            if (choice == "q") return;
            if (choice == "r") {
                scan = true;
            } else if (choice.size() == 1 && choice[0] >= '1' && choice[0] <= '5') {
                if (selected.empty() && choice == "1") {
                    const auto preset = choose_preset();
                    if (preset) preview(design(preset.get(), 48000), 48000);
                } else if (selected.empty()) {
                    std::cout << "Connect a board and rescan first.\n";
                } else {
                    run_mode(selected, static_cast<Mode>(choice[0] - '0'));
                }
            }
        } catch (const std::exception& error) {
            std::cout << error.what() << '\n';
        }
    }
}

int main(int argc, char** argv) try {
    const std::string_view command = argc > 1 ? argv[1] : "help";
    if (argc == 1 || (command == "interactive" && argc == 2)) {
        session();
    } else if (command == "test-tone" && argc == 3) {
        const std::string_view arg = argv[2];
        int hz;
        const auto result = std::from_chars(arg.data(), arg.data() + arg.size(), hz);
        if (result.ec != std::errc{} || result.ptr != arg.data() + arg.size()) fail("Invalid tone frequency");
        if (isatty(STDOUT_FILENO)) fail("Redirect the test tone to a WAV file");
        write_tone(hz);
    } else if (command == "ports" && argc == 2) {
        for (const auto& path : ports()) std::cout << path << '\n';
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
        std::cout << "eqctl [interactive]\n"
                     "eqctl test-tone HZ > tone.wav\n"
                     "eqctl ports\n"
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
