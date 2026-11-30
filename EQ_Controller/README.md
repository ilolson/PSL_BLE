# EQ Controller

A macOS terminal companion for the `sdmay27-19` ioAmp200W RP2350 firmware and TI TAD5112 DAC. It applies up to three stereo parametric peaking filters over the board's USB CDC interface.

## Build

```sh
cd ~/Desktop/EQ_Controller
cmake -S . -B build
cmake --build build
```

The build uses Apple's libcurl and Homebrew's `cmake`, `pkg-config`, and `json-c`.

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
