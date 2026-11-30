# EQ Controller

A macOS terminal companion for the `sdmay27-19` ioAmp200W RP2350 firmware and TI TAD5112 DAC. It applies up to three stereo parametric peaking filters over the board's USB CDC interface.

## Build

```sh
cd ~/Desktop/PSL_BLE/EQ_Controller
cmake -S . -B build
cmake --build build
```

The build uses Apple's libcurl and Homebrew's `cmake`, `pkg-config`, and `json-c`.
The executable includes json-c and can be copied out of the build directory and
run on a compatible Mac. To make it available from any Terminal directory on an
Apple Silicon Mac with Homebrew on your PATH, install it with:

```sh
cmake --install build --prefix /opt/homebrew
eqctl
```

## Run the terminal app

```sh
./build/eqctl
```

Connect the ioAmp200W boards over USB. Select one or more board numbers, or enter `all`. The app groups the firmware’s two serial interfaces by physical USB device. Use `r` to rescan after connecting or disconnecting a board. Mode 1 also previews presets without a connected board.

| Mode | Input |
| --- | --- |
| 1. Default | Flat EQ or an existing preset JSON file |
| 2. Voltage matched | Speaker-output RMS voltage over USB serial |
| 3. Current matched | Speaker-output RMS current over USB serial |
| 4. Real power matched | Firmware's active-power estimate from the sampled speaker voltage and current |
| 5. Microphone matched | MacBook microphone or an external macOS audio input |

### Measure and apply

1. Use mode 1 to apply flat EQ before starting a matching pass. The matching presets replace the DAC’s existing EQ.
2. Play equal-level test tones at 125, 630, and 2500 Hz at a low, fixed playback volume. Route playback to each named amplifier in macOS Sound settings when prompted. Play one board at a time and use the same output volume throughout. The app waits for you to start each tone before capturing.
3. Review the measured, target, and predicted levels and the estimated DAC response. With multiple boards, the target at each frequency is the lowest board reading. With a single board, the lowest of its three readings is the target at all three frequencies. The fit uses three peaking filters with up to 12 dB of cut each.
4. Stop playback on all selected boards and type `apply`. The app checks that each board is idle at the previewed sample rate, holds the amp off during the register writes, and restores its original amp mode after verification. Type `measure` afterward for a second pass that shows the measured change and distance from target.

Generate the included 30-second, −30 dBFS peak stereo tones and play them from a second terminal while the app prompts for measurements:

```sh
for hz in 125 630 2500; do
  ./build/eqctl test-tone "$hz" > "/tmp/ioamp-${hz}.wav"
done
afplay /tmp/ioamp-125.wav
```

Microphone mode requires FFmpeg with AVFoundation and microphone access for Terminal. Select the audio index for the MacBook mic or an external microphone from the list. Keep microphone placement and gain consistent. The firmware’s onboard microphone reports snapshots, so mode 5 uses a macOS audio input for its three-second RMS captures.

### Firmware compatibility

The app uses the CDC protocol in `~/Desktop/sdmay27-19/firmware`. The source checked for this integration has a 64-byte transmit FIFO at USB full speed, which can truncate identification, status, and telemetry lines. Apply the included patch to that firmware checkout, then rebuild and flash the production firmware using your normal board workflow if your current build has the smaller FIFO. USB packet size stays at 64 bytes.

```sh
git -C ~/Desktop/sdmay27-19 apply "$PWD/sdmay27-cdc-tx.patch"
```

## Generate and preview a preset on the M5

Run from a normal macOS Terminal session with Metal access. The launcher uses the installed `mlx-lm` and existing Qwen3.5 9B MLX weights under `~/.lmstudio/models`. It loads the model for each request and performs inference locally.

```sh
./eqctl-mlx suggest "Cut muddy low mids and soften harsh vocals" > listening.json
./build/eqctl preview 48000 listening.json
```

Set `EQ_MLX_MODEL` to the path to a different local MLX model. Set `EQ_MLX_PYTHON` to the Python interpreter with `mlx-lm` installed if the launcher cannot find it via `mlx_lm.generate`.

You can also write a preset yourself. An empty `bands` array restores a flat response.

```json
{"bands":[{"hz":250,"db":-3,"q":0.9},{"hz":3200,"db":-2,"q":1.2}]}
```

Each filter accepts 30–18,000 Hz, −12 to +6 dB, and Q from 0.2 to 8. Positive gain is relative to the rest of the band response. The controller attenuates the numerator by the requested boost to retain headroom, so the preview shows the corresponding drop in overall level.

## Program the board

Connect the board by USB and stop the USB audio stream. Close any serial terminal or dashboard holding the CDC port.

```sh
./build/eqctl ports
```

Use the port shown above in place of `/dev/cu.usbmodemXXXX`.

```sh
PORT=/dev/cu.usbmodemXXXX
./build/eqctl status "$PORT"
./build/eqctl amp-off "$PORT"
./build/eqctl apply "$PORT" listening.json
./build/eqctl amp-auto "$PORT"
```

For natural language directly to the DAC, replace the `apply` line with:

```sh
./eqctl-mlx tune "$PORT" "Cut muddy low mids and soften harsh vocals"
```

The controller reads the board sample rate, snapshots the stereo coefficient registers, powers down the DAC for programming, and verifies each changed register before restoring DAC power. If a write fails it attempts to restore the snapshot. Leave the amp off and reboot the board if rollback fails. Settings live in DAC registers and reset on board restart. Reapply if the USB audio rate changes between 44.1 and 48 kHz.

For a separate LM Studio install with its local server running at `127.0.0.1:1234`, `./build/eqctl suggest MODEL "request"` and `./build/eqctl tune "$PORT" MODEL "request"` use its structured-output API. Use the model ID returned by `/v1/models`.

## Register mapping

The DAC coefficients use the detailed TAD5112 register tables in sections 7.2.5 and 7.2.6. They agree with TI's SLAAEH6 application brief on pages 0x0F and 0x10. Datasheet table 6-18 lists page numbers one higher. The controller uses BQ1/5/9 for channel 1, BQ2/6/10 for channel 2, and preserves unrelated bits in the DSP configuration and DAC power registers.

- [TAD5112 datasheet](https://www.ti.com/lit/ds/symlink/tad5112.pdf)
- [TI programmable biquad application brief](https://www.ti.com/document-viewer/lit/html/SLAAEH6)
