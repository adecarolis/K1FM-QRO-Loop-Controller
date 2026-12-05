# K1FM QRO Loop Controller

![Controller Enclosure](https://github.com/adecarolis/k1fm-qro-loop-controller/raw/main/images/controller-enclosure-7300.jpg)

## Introduction

This controller enables the construction of a relatively inexpensive **Magnetic Loop Antenna** for HF bands, such as [this one](https://k1fm.us/2025/02/k1fm-qro-loop/).

## Specifications

- **ESP32 processor**
- **Control options:**
  - Web interface
  - LCD Display + Pushbuttons / Rotary Encoder
- **Memory management:**
  - Up to 50 memory slots, automatically sorted by frequency
  - Auto-save after successful tuning (the memory at that frequency is updated or created; others are never touched)
  - Automatic memory selection by frequency
- **Automation features (requires [wfweb](https://github.com/adecarolis/wfweb)):**
  - Automatic antenna tuning: one low-power carrier while the capacitor sweeps through the SWR dip
  - Automatic motor positioning for non-memorised frequencies (interpolation)
  - The motor follows the radio when you change frequency
  - Optional tune right after a memory is selected
- **Dynamic configuration:**
  - Set endstop and motor position via the web interface
  - Configure WiFi and the wfweb address without modifying source code
- **REST API v1** for external integration and scripting
- **Firmware updates over WiFi**

## Hardware

The project is inspired by [Jose's (EA7HVO) controller](https://www.instructables.com/Magnetic-Loop-Controller-for-4-Antennas), from which I borrowed the overall concept, enclosure, hardware UI, and numerous other insights.

Jose's project is **excellent and well-proven**. If remote operation is not a priority for you, I highly recommend checking out his work.

All components match EA7HVO's project, except:

1. The control board is a **Wemos D1 R32**, which has the same form factor as an **Arduino Uno** but is powered by an **ESP32** processor.

2. The **Protoneer CNC Shield 3.0** is the same board used in EA7HVO's project, however in this one you **must remove the only resistor on the board (R1)** in order to make it work. You can either cut the resistor using scissors (it is through hole) or you can desolder it.

3. Wires are connected in a different order:

    | Pin Name      | ESP32 GPIO | Protoneer CNC 3.0 Board Pin |
    |--------------|-----------|----------------------------|
    | SCL_PIN      | 26        | ZSTEP                      |
    | SDA_PIN      | 17        | XSTEP                      |
    | BUTTON1_PIN  | 13        | ENDSTOP X-                 |
    | BUTTON2_PIN  | 5         | ENDSTOP Y-                 |
    | BUTTON3_PIN  | 23        | ENDSTOP Z-                 |
    | BUTTON4_PIN  | 14        | ZDIR                        |
    | BUTTON5_PIN  | 18        | SPINDIR                     |
    | ENCODER_PIN1 | 16        | XDIR                        |
    | ENCODER_PIN2 | 19        | SPINENABLE                  |


4. Unlike Jose's boards, all connections to the CNC shield can be made using pin headers without the need to solder anything (the only soldered wires are below the Wemos board, used for 12V power supply).

Apart from these modifications, everything else is the same. This ensures a **well-documented** build process while adding remote operation capabilities and improved memory management.


## Software

**Software has been rewritten from scratch**. Rotation is handled by the FastAccelStepper library, which generates the step pulses in ESP32 hardware with controlled acceleration and deceleration, so the motor keeps moving smoothly while the controller serves the web page or talks to the radio. The biggest additions are the **web interface**, the improved **memory management**, the **automation features**, and the **REST API**.

The entire project can be **emulated online** using [Wokwi](https://wokwi.com/projects/423139990419467265). However, note that the free Wokwi version does not support the web interface, nor the automation features.

Below is a screenshot of the web interface:

![Web Interface](https://github.com/adecarolis/k1fm-qro-loop-controller/raw/main/images/web-interface.png)

## Configuration

When powered on, the controller will start in Access Point mode. Connect to the *K1FM Loop Controller* Wi-Fi network and navigate to **192.168.4.1** in your browser to access the control interface. From there, you can operate the antenna directly. Additionally, you can configure the controller to connect to your home Wi-Fi and set the wfweb address, enabling the automation features.

Once the Wi-Fi parameters are configured, the controller will automatically connect to your home Wi-Fi network on subsequent power-ups, bypassing Access Point mode.

### Endstop Configuration

You must set your capacitor's endstop using the LCD menu or the web interface before using the controller. This is critical — accidentally rotating the shaft past either endstop could irreversibly damage a vacuum capacitor.

### wfweb Integration

Automation features require [wfweb](https://github.com/adecarolis/wfweb) running on a computer connected to your radio. The controller uses its REST API over plain HTTP on port 8081. Set the wfweb address in the web interface (e.g. `http://radio.local:8081/api/v1/radio`), then turn on **Connect to the radio** in the web page's settings (**RadioContr** in the LCD menu).

Tuning has to key the radio, so wfweb must accept REST commands. In wfweb's Shared Station mode (`--shared`) the radio is read-only over REST and tuning will not work.

When radio control is on the controller:
- Polls the radio's current frequency every 300 ms
- With **Follow the radio** on (**AutoMemory** in the LCD menu), moves the motor once the VFO has rested on a new frequency for 0.6 s: to the memory at exactly that frequency, otherwise to a position interpolated between the neighbouring memories (within 1 MHz each side), otherwise to the nearest memory within 50 kHz
- Only moves when the expected position has changed by more than a few steps, so small VFO changes keep a tuned or hand-made correction, and never moves while the radio is transmitting
- Sets the radio to a memory's frequency whenever you select that memory (web page, buttons or API)
- With **Tune after I select a memory** on, also runs a tune after each selection. This transmits; with it off, selecting a memory never transmits

## Tuning Algorithm

A tune (web page, LCD menu **Auto Tune**, memory selection or `POST /api/v1/tune`) works the way an operator tunes by hand: one low-power carrier, turning the capacitor through the dip while watching SWR.

1. **Measure first.** The radio is switched to FM at about 4 W and keyed, and SWR is read where the motor already is. At 1.10 or better the antenna is already tuned and the tune ends there, after about a second of carrier.
2. **Pre-position.** Otherwise, unless SWR shows the motor is already on the side of the dip, it moves to the memory or interpolated position. Magnetic loop positions drift with weather and the drive has some mechanical give, so this is a starting point only.
3. **Sweep.** The capacitor sweeps up and then down through a window around that point while SWR is sampled. The IC-7300 meter reads a flat 1.00 across the bottom of the dip, so the centre is taken halfway between the points where SWR crosses the same level on each side. Averaging the up and down sweeps cancels the meter lag and gear backlash.
4. **Search, if needed.** If the dip is not inside the window (a misleading memory), the tuner turns towards lower SWR, stops once SWR rises again past the dip, and sweeps there. The window width is learned per band from the last good tune, because the dip spans many more steps on 160 m than on 80 m.
5. **Finish.** The motor approaches the centre from below, SWR is read once more, the radio is unkeyed and its mode and power are restored.

**Power step (optional, per band).** On 160 m this loop's resonance drops within the first 3–4 seconds of full power (2.3 kHz at 1831 kHz, more lower in the band), then holds, and comes back in about two minutes. A 4 W tune is therefore not where the antenna sits while transmitting. A band's **tune power** (web page, *Do not touch*; 4 W by default) adds one carrier at that power after the 4 W tune, never above the power the radio is set to. For 4 seconds the motor follows the dip as the antenna warms (the dip only moves one way, so the motor steps up whenever SWR reaches 1.3), which keeps the radio at full power and the motor near the dip. Then, with the dip standing still, the motor goes down to the lower flank and makes one slow pass up through the dip (turning back at SWR 1.7), centres between the two flanks and confirms. This takes about 10 s of carrier and is capped at 15 s. Memories on such a band hold the warm position. If the step fails, the motor goes back to the 4 W centre and nothing is saved.

**Tuning range.** A tune is refused, without transmitting, outside the loop's tuning range (1300–6100 kHz by default, also under *Do not touch*), and Follow the radio does not move the motor there.

The 4 W part of a tune is capped at 20 s of carrier. If the radio produces no RF power the tune aborts instead of mistaking it for a perfect match. The menu button or the web page's abort stops a tune at any time.

On success (SWR ≤ 1.2), the result is saved only if it is useful. "Close" below means half the dip's width in steps: two positions closer than that cannot be told apart on the air.

- A memory at exactly the tuned frequency is updated.
- Otherwise, if the memories already give a close position for that frequency (by interpolation or the nearest memory), nothing is saved.
- Otherwise a new memory is created.
- When all 50 memories are used, the one its two neighbours predict best is dropped to make room.
- A result is also evidence about the memories within 50 kHz. One is proven wrong when it is on the wrong side of the result (a higher frequency always needs more steps), or when it is less than half a dip away in frequency and clearly not where the result puts it. One tune is not enough, because the drive can be off for minutes after a long move: a memory is removed on its second strike, at least 10 minutes after the first, and a tune that agrees with it clears the strike. Strikes are forgotten at restart.

**Failed tunes are never saved.** A tune that ended at the first measurement leaves a memory at that frequency alone unless it is off by more than half the dip width. The tune report (`GET /api/v1/tune/last`) says what was saved, removed or dropped.

## REST API

The controller exposes a REST API at `/api/v1/`. All endpoints return JSON.

| Method | Endpoint | Description |
|--------|----------|-------------|
| GET | `/api/v1/status` | Current position, frequency, SWR, flags |
| GET | `/api/v1/memories` | All saved memories |
| POST | `/api/v1/memories` | Add or update a single memory |
| PUT | `/api/v1/memories` | Bulk replace all memories |
| GET | `/api/v1/memories/{index}` | Single memory by index |
| PUT | `/api/v1/memories/{index}` | Update memory by index |
| DELETE | `/api/v1/memories/{index}` | Delete memory by index |
| POST | `/api/v1/memories/{index}/select` | Move motor to memory position |
| GET | `/api/v1/settings` | Export settings |
| PUT | `/api/v1/settings` | Update settings, including `tuneRangeLoKhz` / `tuneRangeHiKhz` and the per-band tune power in watts (`tunePower160`, `tunePower80`, `tunePower60`, `tunePower40`, …; 4–100) |
| POST | `/api/v1/step/{dir}/{n}` | Step motor ±n steps (`dir`: `up` or `down`) |
| GET | `/api/v1/motion` | Current motor speed and acceleration |
| PUT | `/api/v1/motion` | Change speed and acceleration until the next restart (for testing) |
| POST | `/api/v1/tune` | Start a tune in the background (202). `?save=0` skips saving the result, `?preposition=0` starts from where the motor is |
| GET | `/api/v1/tune/last` | State, outcome and raw SWR samples of the current or last tune |
| POST | `/api/v1/tune/abort` | Abort a running tune |
| POST | `/api/v1/swr` | Measure SWR without tuning (202, result in `/api/v1/tune/last`) |
| GET | `/api/v1/info` | Version, build date, network, OTA slot size |
| POST | `/api/v1/firmware` | Install a firmware image (multipart field `firmware`), then restart |

## Firmware updates over WiFi

The first install needs USB (`pio run -t upload`). After that, any of these works:

- **Web page:** Settings → *Do not touch* → *Update firmware…*, then pick `.pio/build/esp32/firmware.bin`.
- **PlatformIO:** `pio run -e ota -t upload --upload-port <controller-ip>`
- **Script:** `python3 tools/ota_upload.py <controller-ip>` sends the last `pio run` build, waits for the restart and prints the new version.
- **curl:** `curl -F firmware=@.pio/build/esp32/firmware.bin http://<controller-ip>/api/v1/firmware`

The new image goes into the spare flash slot and is verified (checksum and SHA-256) before the controller switches to it, so a bad or interrupted upload leaves the running firmware alone. Updates are refused while the motor is energized, a tune runs or adjust mode is on, so the restart always finds the position saved and the radio unkeyed. Memories and settings are kept. There is no automatic rollback: if a new build crashes at boot, reflash over USB. There is no password either, so anyone on the LAN who can open the page can flash it.

## Planned Improvements

- ~~Automatic memory selection~~ DONE
- ~~Automatic antenna tuning~~ DONE
- ~~Dynamic endstop configuration~~ DONE
- ~~OTA configuration management (WiFi / wfweb)~~ DONE
- ~~Firmware updates over WiFi~~ DONE
- ~~REST API~~ DONE
- ~~Adaptive tuning algorithm with memory interpolation~~ DONE
- Generalize capacitance calculation to support other capacitors

## Disclaimer

This project is provided as is, without any express or implied warranties.
The author assumes no responsibility for any damage, malfunctions, or regulatory violations resulting from the use of this controller.
**Use at your own risk.**

## License

This project is licensed under the MIT License.
You are free to use, modify, and distribute it, provided that the original license and attribution remain intact.
