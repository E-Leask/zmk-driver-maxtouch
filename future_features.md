# Future Features Architecture: Sensitivity & Multi-Touch Gestures

This document outlines what would need to be added to **this driver** (`zmk-driver-maxtouch`), **ZMK user config** (`zmk-config`), and **ZMK Studio** to support user-configurable mouse sensitivity and multi-touch interactions (page scroll, tap-to-click, and pinch-to-zoom).

---

## 1. Current Pipeline & Architectural Context

Today, [`input_maxtouch.c`](drivers/input/input_maxtouch.c) processes each `T100` finger message individually inside `mxt_proc_message()` and emits both relative movement (`INPUT_REL_X/Y`) and multi-touch absolute coordinates (`INPUT_ABS_MT_SLOT`, `INPUT_ABS_X/Y`, `INPUT_BTN_TOUCH`).

```mermaid
flowchart LR
    HW["mXT144U\nT100 (Slots 0..4)\nT24 (1-Touch Gestures)\nT27 (Pinch/Stretch/Rotate)"] --> DRV["zmk-driver-maxtouch\n(input_maxtouch.c)"]
    DRV -->|"INPUT_REL_X/Y\nINPUT_REL_WHEEL/HWHEEL\nINPUT_BTN_*"| SUB["Zephyr Input\nSubsystem"]
    SUB --> LIS["ZMK input-listener\n(&zip_* processors)"]
    LIS --> HID["ZMK HID Output\n(Mouse + Keyboard)"]
    ST["ZMK Studio"] -.->|"Keymap / Behavior\nRebinding (Native)"| LIS
    ST -.->|"Live Sliders\n(Custom RPC Module)"| DRV
```

> [!IMPORTANT]
> **Two key constraints shape the design:**
> 1. **On-chip gestures (`T24`/`T27`) + `T100` cursor coordination**: The mXT144U includes on-chip gesture processors (`T24` and `T27`) that can offload tap, double-tap, tap-and-press, pinch, stretch, and rotate directly to the touch controller. However, `T100` still emits raw finger coordinates concurrently (and currently emits `INPUT_REL_X/Y` for *every* active finger), and 2-finger parallel scroll is **not** a native `T27` gesture. The driver therefore needs a **hybrid approach**: configure and decode `T24`/`T27` reports while coordinating `T100` frames so 2-finger drags scroll instead of moving the cursor (and suppress cursor motion during `T27` pinch/stretch).
> 2. **ZMK exposes a standard HID Mouse, not a HID Precision Touchpad**: ZMK's core `zmk,input-listener` understands relative pointer motion (`INPUT_REL_X/Y`), scroll wheels (`INPUT_REL_WHEEL/HWHEEL`), and buttons (`INPUT_BTN_*`). It does **not** natively translate `INPUT_ABS_MT_SLOT` multi-touch streams into OS gestures, so all on-chip (`T24`/`T27`) and `T100` gestures must be translated into standard Zephyr relative/key events.

---

## 2. Control Over Mouse Sensitivity

There are three levels of user control, ranging from zero-driver-code static config to live runtime tuning.

### Option A: Static ZMK Config (Works Today — No Driver Changes)

ZMK already ships built-in scaler input processors via `#include <input/processors.dtsi>`.

- **ZMK Config (`.keymap` / `.overlay`)**:
  ```dts
  #include <input/processors.dtsi>

  &maxtouch_listener {
      device = <&maxtouch>;
      /* Base sensitivity: <multiplier divisor> (keep both <= 16 to avoid overflow) */
      input-processors = <&zip_xy_scaler 1 2>;

      /* Optional layer override for slow precision ("sniper") mode */
      precision_mode {
          layers = <SNIPER_LAYER>;
          input-processors = <&zip_xy_scaler 1 6>;
      };
  };
  ```
- **Driver changes**: None.
- **ZMK Studio**: Users can already rebind which key activates `SNIPER_LAYER` (or multiple speed layers) directly in standard ZMK Studio.
- **Limitation**: Changing exact multiplier/divisor values requires rebuilding and flashing firmware, and integer division in `&zip_xy_scaler` can drop sub-pixel deltas during very slow movement if fractional remainders aren't accumulated.

### Option B: Driver-Side Sensitivity & Smoothing Controls

Because the mXT144U reports high-resolution coordinates (`0..1919 × 0..1079`), fine-grained scaling and jitter filtering work best with fractional remainder accumulation in the driver.

- **Driver Changes**:
  - **[`microchip,maxtouch.yaml`](dts/bindings/input/microchip,maxtouch.yaml)**: Add optional DT properties:
    - `sensitivity-mul` / `sensitivity-div` (default `1` / `1`, or fixed-point scale e.g. `100` = 1.0×)
    - `move-hysteresis-initial` / `move-hysteresis-next` (optional overrides for `T100.movhysti` / `T100.movhystn` to control deadzone vs. micro-movement responsiveness)
    - Optional pointer acceleration parameters (e.g., `accel-enable`, `accel-threshold`, `accel-factor`)
  - **[`input_maxtouch.h`](drivers/input/input_maxtouch.h) & [`input_maxtouch.c`](drivers/input/input_maxtouch.c)**:
    - Store signed fixed-point remainders (`rem_x`, `rem_y`) in `struct mxt_data` so dividing slow movements preserves sub-unit motion across frames instead of truncating to `0`.
    - Reset `rem_x`/`rem_y` on finger lift (`UP`).
- **ZMK Config**: Users set those properties on the `&maxtouch` devicetree node in their shield/board overlay.

### Option C: Runtime Sensitivity Control & ZMK Studio Integration

> [!NOTE]
> **ZMK Studio Scope**: Upstream ZMK Studio natively supports **keymap editing** (assigning and rebinding behaviors on layers). It does **not** natively include a generic settings/slider UI for arbitrary driver parameters.

There are two ways to expose runtime sensitivity control to users:

1. **Keymap-Driven Runtime Control (Compatible with Standard ZMK Studio)**
   - **Driver / Module Changes**:
     - Expose a runtime setter API (e.g., `mxt_set_sensitivity(dev, mul, div)` or index into a preset table) in the driver.
     - Persist the chosen sensitivity across reboots using Zephyr's `CONFIG_SETTINGS` subsystem (`settings_save_one("mxt/sens", ...)`).
     - Add a custom ZMK behavior (`zmk,behavior-maxtouch-sens`) supporting actions like `MXT_SENS_INC`, `MXT_SENS_DEC`, `MXT_SENS_SET(n)`, and `MXT_SENS_RESET`.
   - **ZMK Config**: Enable `CONFIG_SETTINGS=y` and bind `&mxt_sens MXT_SENS_INC` / `&mxt_sens MXT_SENS_DEC` in the keymap.
   - **ZMK Studio**: Works out of the box — once the behavior is registered with ZMK Studio behavior metadata, users can place or move the sensitivity increase/decrease/preset keys anywhere on their layout inside standard ZMK Studio.

2. **Live Sliders in ZMK Studio UI (Requires Custom RPC / Community Module)**
   - **ZMK Config (`west.yml` + `.conf`)**: Pull in a runtime input-processor module + custom Studio RPC protocol fork/extension (e.g., the community `zmk-module-runtime-input-processor` / `zmk-feature-custom-settings` pattern) with `CONFIG_ZMK_STUDIO=y` and `CONFIG_ZMK_RUNTIME_INPUT_PROCESSOR=y`.
   - **Driver Changes**: None if scaling is done by a runtime ZMK input processor attached to `&maxtouch_listener`; alternatively, expose driver parameters via a custom ZMK Studio RPC handler.
   - **Trade-off**: Gives true live sliders in the browser UI, but depends on custom/experimental ZMK Studio RPC extensions until upstream ZMK Studio adds a standardized plugin/settings protocol.

---

## 3. Multi-Touch Interactions (Scroll, Tap-to-Click, Pinch-to-Zoom)

### On-Chip Gesture Objects Available on This mXT144U

Per the mXT144U 1.0 Protocol Guide (Sections 5.2–5.3) and our live Object Table dump ([`mxt144u_object_configuration.md`](mxt144u_object_configuration.md)), **this DualSense mXT144U module includes `T24` and `T27` in hardware** (currently disabled in NVM with `CTRL = 0x00`):

| Object | Present on DualSense Module? | Address / Size / Report IDs | On-Chip Capabilities |
| :--- | :---: | :--- | :--- |
| **`T24` One-Touch Gesture Processor** | **Yes** (Obj 13) | `0x04B0` / 19 B / **4 Report IDs** | `Press`, `Release`, `Tap`, `Double-tap`, `Flick`, `Drag`, `Short/Long/Repeat Press`, `Tap-and-press`, `Tap-and-touch`, `Throw` (up to `NUMGEST = 4` concurrent touches) |
| **`T27` Two-Touch Gesture Processor** | **Yes** (Obj 15) | `0x04D3` / 7 B / **1 Report ID** | **`Pinch`** (zoom out), **`Stretch`** (zoom in), **`Rotate`** (CW/CCW) with center `(X, Y)`, `ANGLE`, and 16-bit separation `SEP`. **Requires `T24` enabled.** |
| `T93` Touch Sequence Processor | **No** (omitted in OEM FW) | — | Double-tap wake sequence (standard mXT144U only; not in this module's 34-object table) |
| `T115` / `T116` Symbol Gestures | **No** (omitted in OEM FW) | — | Drawn symbols & multi-touch long strokes (standard mXT144U only; not in this module's object table) |

> [!NOTE]
> **What `T24`/`T27` give us vs. what the driver still handles:**
> - **Tap, double-tap, tap-and-press, flick/throw**: Detected **on-chip by `T24`** (no MCU timers/travel math needed for 1-finger taps; 2-finger tap only needs combining simultaneous `T24` `TAP` reports across Report IDs `0` and `1` within a short window, as explicitly suggested in Protocol Guide §5.2.1).
> - **Pinch-to-zoom (and optional rotate)**: Detected **on-chip by `T27`** (`PINCH` / `STRETCH` bits + `ZOOMTHR` hardware threshold + 16-bit `SEP` distance).
> - **2-finger page scroll**: **Not a built-in `T27` gesture** (`T27` only detects `Pinch`, `Stretch`, and `Rotate`). Smooth 2-finger scrolling still needs lightweight driver-side centroid tracking on `T100` while suppressing `INPUT_REL_X/Y` whenever `active_fingers >= 2` or `T27` is actively reporting a pinch/stretch.
> - **Firmware verification note**: Because this DualSense mXT144U uses custom OEM firmware (`T51+8 = 0x80` unlock and the `T44=0` quirk on single messages), enabling `T24`/`T27` should first be validated on hardware to confirm their report IDs flow cleanly through `T5` alongside `T100`.

### Core Prerequisite: `T24`/`T27` Object Support + Frame-Level `T100` Coordination

**What changes in [`input_maxtouch.h`](drivers/input/input_maxtouch.h) & [`input_maxtouch.c`](drivers/input/input_maxtouch.c):**
- **Object Table discovery (`mxt_load_object_table()`)**: Record `t24_address`, `t24_first_report_id`, `t24_num_report_ids` (4), and `t27_address`, `t27_report_id` (1).
- **Config structs (`input_maxtouch.h`)**: Add packed `struct mxt_proci_onetouchgestureprocessor_t24` (19 bytes: `ctrl`, `numgest`, `gesten`, `process`, timeouts `tapto`..`reppressto`, thresholds `flickthr`..`throwthr`) and `struct mxt_proci_twotouchgestureprocessor_t27` (7 bytes: `ctrl`, `numgest`, `reserved`, `gesten`, `rotatethr`, `zoomthr`).
- **Frame-level `T100` coordination (`mxt_report_data()`)**: Collect all `T100`, `T24`, and `T27` messages in a batch before emitting `INPUT_REL_X/Y` or `INPUT_REL_WHEEL/HWHEEL`:
  - `1` active finger (and no `T27` active) → emit `INPUT_REL_X/Y` cursor motion.
  - `2` active fingers + `T27` `PINCH`/`STRETCH` received → emit zoom events and suppress cursor/scroll.
  - `2` active fingers + no `T27` `PINCH`/`STRETCH` → emit 2-finger scroll (`INPUT_REL_WHEEL`/`HWHEEL`) from `T100` centroid delta and suppress cursor motion.
  - Brief post-2-finger cooldown (50–100 ms) when one finger lifts first so releasing a scroll/pinch doesn't jitter the cursor.

```mermaid
stateDiagram-v2
    [*] --> IDLE
    IDLE --> CURSOR_1F: 1 finger in T100
    CURSOR_1F --> IDLE: all fingers lift\n(T24 TAP -> LCLK)
    CURSOR_1F --> TWO_FINGER: 2nd finger lands
    IDLE --> TWO_FINGER: 2 fingers land
    TWO_FINGER --> T27_PINCH_ZOOM: T27 PINCH / STRETCH report
    TWO_FINGER --> SCROLL_2F: T100 parallel centroid motion
    TWO_FINGER --> IDLE: all fingers lift\n(2x T24 TAP -> RCLK)
    T27_PINCH_ZOOM --> IDLE: all fingers lift
    SCROLL_2F --> IDLE: all fingers lift
```

---

### 3a. Page Scroll (2-Finger Scroll)

Because `T27` only handles pinch, stretch, and rotate (not parallel 2-finger panning), 2-finger scroll uses `T100` centroid deltas coordinated with `T27`:

- **Driver Changes (`zmk-driver-maxtouch`)**:
  - When `active_fingers == 2` and `T27` is **not** actively reporting `PINCH`/`STRETCH`:
    - Compute the midpoint/centroid `(cx, cy) = ((x0 + x1) / 2, (y0 + y1) / 2)`.
    - Apply a configurable divisor with fractional remainder accumulation (`scroll_rem_x`, `scroll_rem_y`) so scrolling isn't overly fast (mXT144U coordinates are ~10× finer than scroll wheel ticks).
    - Emit `input_report_rel(dev, INPUT_REL_WHEEL, -sy, ...)` and `input_report_rel(dev, INPUT_REL_HWHEEL, sx, true, K_NO_WAIT)` instead of `INPUT_REL_X/Y`.
    - Suppress cursor jump during finger-lift transition: if 1 of the 2 fingers lifts after scrolling, ignore cursor deltas for a brief cooldown (e.g. 50–100 ms) or until all fingers lift.
  - **DT Binding ([`microchip,maxtouch.yaml`](dts/bindings/input/microchip,maxtouch.yaml))**:
    - `two-finger-scroll` (`boolean`)
    - `scroll-divisor` (`int`, e.g., default `16`–`32`)
    - `scroll-invert-x` / `scroll-invert-y` (`boolean`, for "natural" vs. traditional scrolling)
    - `scroll-deadzone` (`int`)
- **ZMK Config**:
  - Enable `CONFIG_ZMK_POINTING=y` (and `CONFIG_ZMK_POINTING_SMOOTH_SCROLLING=y` if high-resolution smooth wheel reports are desired on supported OSes).
  - Users can further scale or invert scroll per-layer using `&zip_scroll_scaler` on `&maxtouch_listener`.
- **ZMK Studio**:
  - Same pattern as sensitivity: expose toggle/preset behaviors (e.g., invert natural scroll, cycle scroll speed) so users can bind them in ZMK Studio, or use runtime input processor modules for live tuning.

---

### 3b. Tap for Mouse Click (Using On-Chip `T24` One-Touch Gestures)

Instead of implementing tap timers and travel-radius tracking from scratch on the keyboard MCU, configure **`T24`** on-chip (Protocol Guide §5.2):

- **Driver Changes (`zmk-driver-maxtouch`)**:
  - **Configure `T24` in `mxt_load_config()`**:
    - `CTRL`: Set `ENABLE` (Bit 0) | `RPTEN` (Bit 1) | `DISRPTTAPMOV` (Bit 2, suppresses accidental taps while moving).
    - `NUMGEST`: Set to `2` (or `3` if 3-finger middle-click tap is desired; up to `4` supported).
    - `GESTEN` (bytes 2–3): Enable `TAP` (Bit 2), optionally `DBLTAP` (Bit 3) and `TAPTCH` (byte 3 Bit 2, for tap-and-drag).
    - `PROCESS` (byte 4): Set `DBLTAPEN` (Bit 3) if using double-tap / tap-and-press / tap-and-touch.
    - `TAPTO` (byte 5): Max tap duration in **4 ms units** (e.g., `50` = 200 ms; `0` = default 300 ms).
    - `TAPTHR` (bytes 15–16, 16-bit): Max movement distance in `T100` counts for a valid tap (e.g., `25`–`40`).
  - **Decode `T24` messages in `mxt_proc_message()`**:
    - Report IDs `t24_first_report_id .. t24_first_report_id + 3` correspond to touch gesture slots `0..3`.
    - Byte 1 (`STATUS` low nibble `0x0F`) gives the event code: `3` = `Tap`, `4` = `Double-tap`, `10` = `Tap-and-press`, `12` = `Tap-and-touch`.
  - **1-finger vs. 2-finger / 3-finger tap aggregation**:
    - **1-finger tap**: Single `T24` `Tap` (`event == 3`) with no companion tap within a short coalesce window (~30–50 ms) → emit `INPUT_BTN_0` (Left Click) press + delayed release (`k_work_delayable`, ~30 ms).
    - **2-finger tap (Right Click)**: Two `T24` `Tap` events on distinct `T24` report IDs within the coalesce window → emit `INPUT_BTN_1` (Right Click). *(This matches Microchip's recommended pattern in Protocol Guide §5.2.1.)*
    - **3-finger tap (Middle Click, optional)**: Three `T24` `Tap` events within the coalesce window → emit `INPUT_BTN_2`.
    - **Optional Tap-and-Drag**: On `T24` `Tap-and-touch` (`event == 12`) or `Tap-and-press` (`event == 10`), hold `INPUT_BTN_0` down until `T24` `Release` (`event == 2`) / finger lift.
  - **Fallback**: If hardware testing reveals the OEM firmware restricts `T24` reporting on `T5`, the same DT properties can transparently drive a fallback MCU tap classifier using `T100` timestamps/displacement.
  - **DT Binding ([`microchip,maxtouch.yaml`](dts/bindings/input/microchip,maxtouch.yaml))**:
    - `tap-to-click` (`boolean`)
    - `tap-max-time-ms` (`int`, default `200`, mapped to `T24.TAPTO = ms / 4`)
    - `tap-max-distance` (`int`, default `30`, mapped to `T24.TAPTHR`)
    - `tap-release-ms` (`int`, default `30`)
    - `two-finger-right-click` (`boolean`)
    - `three-finger-middle-click` (`boolean`)
    - `tap-and-drag` (`boolean`)
- **ZMK Config**:
  - Works automatically with `CONFIG_ZMK_POINTING=y` (`INPUT_BTN_0` = Left, `INPUT_BTN_1` = Right, `INPUT_BTN_2` = Middle).
  - If a user wants to remap 2-finger or 3-finger tap to a custom macro or key (e.g. Back/Forward or Mission Control), they can attach ZMK's built-in `&zip_button_behaviors` processor to `&maxtouch_listener`:
    ```dts
    tap_behaviors: tap_behaviors {
        compatible = "zmk,input-processor-button-behaviors";
        #input-processor-cells = <0>;
        codes = <INPUT_BTN_0 INPUT_BTN_1 INPUT_BTN_2>;
        bindings = <&mkp LCLK>, <&mkp RCLK>, <&mkp MCLK>;
    };
    ```
- **ZMK Studio**:
  - Toggling tap-to-click on/off at runtime can be exposed as a bindable custom behavior (`&mxt_tap_toggle`, toggling `T24.CTRL` or driver dispatch) persisted with `CONFIG_SETTINGS`.
  - Note: `&zip_button_behaviors` bindings are currently defined in DT (not exposed as editable keys on the physical keymap in upstream ZMK Studio).

---

### 3c. Pinch-to-Zoom (Using On-Chip `T27` Two-Touch Gestures)

> [!WARNING]
> **HID Protocol Constraint**: Even though the mXT144U detects pinch and stretch **on-chip via `T27`**, standard USB/BLE HID Mouse has **no native "pinch zoom" report**. Desktop operating systems expect either:
> - **Emulated keyboard + scroll shortcuts** (`Ctrl + Wheel Up/Down` on Windows/Linux, or `Cmd + =` / `Cmd + -` on macOS), **OR**
> - A full **HID Precision Touchpad (PTP)** report descriptor (Digitizer Usage Page `0x0D`), which ZMK does not yet implement in upstream core.

#### Recommended Approach: On-Chip `T27` Pinch/Stretch → ZMK Behavior Mapping

Rather than computing `hypot()` distance deltas on the MCU or hardcoding `Ctrl + Scroll` inside a Zephyr input driver (which is OS-dependent), let **`T27`** do the pinch/stretch recognition on-chip and map its events through ZMK behaviors:

1. **Driver Changes (`zmk-driver-maxtouch`)**:
   - **Configure `T27` (requires `T24` enabled!) in `mxt_load_config()`**:
     - `CTRL` (byte 0): Set `ENABLE` (Bit 0) | `RPTEN` (Bit 1).
     - `NUMGEST` (byte 1): Set to `1` (pairs touches 0 & 1).
     - `GESTEN` (byte 3): Set `STRETCH` (Bit 7) | `PINCH` (Bit 5) (and optionally `ROTATE` Bit 6 for future rotate gestures).
     - `ZOOMTHR` (bytes 5–6, 16-bit): Minimum separation change in `T100` units required to trigger a `PINCH` or `STRETCH` report.
   - **Decode `T27` messages in `mxt_proc_message()`**:
     - Match `msg->report_id == data->t27_report_id`.
     - Byte 1 (`STATUS`):
       - Bit 7 (`0x80` = `STRETCH`) → Zoom In
       - Bit 5 (`0x20` = `PINCH`) → Zoom Out
       - *(Bonus: Bit 6 `0x40` = `ROTATE` + Bit 4 `0x10` = `ROTATEDIR` if rotate shortcuts are ever desired.)*
     - Bytes 6–7 (`SEP`, 16-bit): Current inter-finger separation distance (can optionally be used to rate-limit or step zoom ticks via `pinch-step`).
     - Emit a short synthetic key/button pulse (e.g., `INPUT_BTN_3` / `INPUT_KEY_ZOOMIN` for `STRETCH`, `INPUT_BTN_4` / `INPUT_KEY_ZOOMOUT` for `PINCH`) and mark the gesture frame as `T27_PINCH_ZOOM` so `T100` doesn't simultaneously scroll or move the cursor.
   - **DT Binding ([`microchip,maxtouch.yaml`](dts/bindings/input/microchip,maxtouch.yaml))**:
     - `pinch-to-zoom` (`boolean`)
     - `pinch-zoom-threshold` (`int`, mapped directly to `T27.ZOOMTHR`)
     - `pinch-in-code` / `pinch-out-code` (`int`, configurable Zephyr input codes)
2. **ZMK Config (`.keymap`)**:
   - Map the zoom-in and zoom-out input codes via `&zip_button_behaviors` to OS-appropriate macros:
     - **Windows / Linux**: macro holding `LCTRL` + `&msc SCRL_UP` / `&msc SCRL_DOWN` (or `&kp LC(EQUAL)` / `&kp LC(MINUS)`).
     - **macOS**: `&kp LG(EQUAL)` / `&kp LG(MINUS)` (or `Ctrl + Scroll` if using macOS accessibility zoom).
   - Users on dual-OS setups can put different `&zip_button_behaviors` overrides on their Windows vs. macOS base layers.
3. **ZMK Studio**:
   - Users can switch OS layers (changing zoom bindings automatically) or toggle pinch-to-zoom via a bindable behavior (`&mxt_pinch_toggle`).

#### Alternative Long-Term Approach: Native HID Precision Touchpad (PTP)
- **What it would require**: Upstream/custom changes to ZMK's core HID descriptor (`app/src/hid.c` / `zmk/hid.h`) to declare a Windows Precision Touchpad / HID Digitizer collection (`Usage Page 0x0D`, Contact ID, Tip Switch, Confidence, X, Y, Scan Time, Contact Count, plus Feature Reports for Input Mode and THQA Certification).
- **Driver changes**: Simply forward raw `INPUT_ABS_MT_SLOT`, `INPUT_ABS_X/Y`, `INPUT_BTN_TOUCH` (which `input_maxtouch.c` *already emits*).
- **Pros**: Native, smooth pinch-to-zoom, 3/4-finger OS swipes, and built-in OS Settings sliders for sensitivity, natural scroll, and tap-to-click with zero firmware gesture code.
- **Cons**: Much larger engineering effort inside ZMK core HID + BLE GATT HOGP report maps, and does not work on hosts that only expect a standard HID mouse.

---

## 4. Summary Matrix & Suggested Implementation Order

| Feature | On-Chip (`mXT144U`) | `zmk-driver-maxtouch` (Driver + DT) | `zmk-config` (Overlay / Keymap / Kconfig) | ZMK Studio |
| :--- | :--- | :--- | :--- | :--- |
| **Sensitivity (Static)** | Optional `T100` `MOVHYSTI`/`MOVHYSTN` | None (or optional fixed-point mul/div + `T100` hysteresis in DT) | `&zip_xy_scaler` + optional precision layer override | Rebind speed-layer keys natively |
| **Sensitivity (Runtime)** | — | Setter API + `CONFIG_SETTINGS` persistence + custom `&mxt_sens` behavior | `CONFIG_SETTINGS=y`, bind `&mxt_sens` keys (or community runtime processor module) | Bind `&mxt_sens` natively; live sliders require custom RPC module |
| **2-Finger Scroll** | None (`T27` lacks pan/scroll) | Frame-level `T100` centroid delta when 2F & not pinching; emit `INPUT_REL_WHEEL/HWHEEL`; DT `scroll-*` props | `CONFIG_ZMK_POINTING=y`, optional `SMOOTH_SCROLLING`, `&zip_scroll_scaler` | Optional bindable toggle/preset behaviors |
| **Tap-to-Click (1/2/3F)** | **`T24`** (`TAP`, `DBLTAP`, `TAPTCH`, `TAPTO`, `TAPTHR`) | Enable/parse `T24` report IDs `0..3`; coalesce simultaneous taps → `INPUT_BTN_0/1/2` + delayed release; DT `tap-*` props | Works automatically; optional `&zip_button_behaviors` to remap | Optional bindable `&mxt_tap_toggle` behavior |
| **Pinch-to-Zoom** | **`T27`** (`PINCH`, `STRETCH`, `ZOOMTHR`, `SEP`; requires `T24`) | Enable/parse `T27` report ID; emit synthetic zoom-in/out codes & suppress `T100` cursor/scroll; DT `pinch-*` props | `&zip_button_behaviors` mapping zoom codes to OS macros (`Ctrl+Wheel` or `Cmd +/-`) | Layer-based OS switching or `&mxt_pinch_toggle` behavior |

### Recommended Phased Roadmap
1. **Phase 1 — Static Sensitivity**: Use ZMK's built-in `&zip_xy_scaler` first to test what feels good on hardware; add driver-side fractional scaling only if low-speed precision truncation is noticeable.
2. **Phase 2 — Hardware Verification of `T24` & `T27`**: Enable `T24` + `T27` in a quick test build and verify their report IDs arrive cleanly through `T5` on this DualSense firmware (confirming whether `T51+8 = 0x80` passes `T24`/`T27` messages just like `T100`).
3. **Phase 3 — Frame-Level `T100` Coordination + 2-Finger Scroll**: Refactor `mxt_report_data()` so 1-finger moves the cursor and 2-finger parallel motion emits `INPUT_REL_WHEEL/HWHEEL` (stopping 2-finger drags from double-moving the cursor).
4. **Phase 4 — On-Chip Tap-to-Click (`T24`) & Pinch-to-Zoom (`T27`)**: Wire `T24` `TAP` / `TAPTCH` to `INPUT_BTN_0/1/2` and `T27` `PINCH`/`STRETCH` to synthetic codes mapped via `&zip_button_behaviors`.
5. **Phase 5 — Runtime Settings & Studio Behaviors**: Add `CONFIG_SETTINGS` persistence + custom behaviors (or evaluate upstream ZMK Studio's custom settings support when ready).
