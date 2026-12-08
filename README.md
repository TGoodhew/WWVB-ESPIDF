# WWVB Emulator for ESP32

This ESP-IDF project generates a local WWVB-compatible 60 kHz signal on an ESP32 so nearby radio-controlled clocks can synchronize from a local source instead of relying on the over-the-air broadcast.

The firmware provisions Wi-Fi over BLE, synchronizes UTC from SNTP, encodes the WWVB time frame, and drives a 60 kHz carrier with WWVB-style pulse-width modulation.

> [!NOTE]
> The standard build sends WWVB's amplitude time code, which most radio-controlled clocks use.
> WWVB's phase-modulated time code, for clocks built on the Everset ES100 receiver, is available as
> an **experimental build option, off by default**. It has been checked on the bench against the
> NIST format, but **no phase-modulation receiver has decoded it yet**, so it is unverified. See
> [Phase modulation (experimental)](#phase-modulation-experimental).

## Repository Layout

- `main/main.c` contains system startup, BLE provisioning, Wi-Fi handling, the start of
  transmission at the first SNTP sync, the second tick and carrier keying, frame buffering, the
  transmit window, DST calculation and the `HEALTH` log.
- `main/wwvb_codec.c` and `main/wwvb_codec.h` encode the WWVB frame: which symbol goes in each of
  the 60 seconds of a minute, for both the amplitude and the phase time code.
- `main/ntp_client.c` is the firmware's own SNTP client (a FreeRTOS task using lwIP sockets), and
  `main/ntp_math.c` holds its packet handling, sample filter and crystal frequency correction, kept
  free of ESP-IDF calls so they can be unit tested.
- `main/Kconfig` defines the project-specific `menuconfig` options.
- `sdkconfig.defaults` sets the board's flash size, partition table and Bluetooth options.
  `sdkconfig.pm.defaults` and `sdkconfig.carrier_test.defaults` are layered on it for the
  phase-modulation and carrier test builds. `partitions.csv` is the partition table.
- `test/` is a separate ESP-IDF Unity test project for codec logic, frame generation, second-tick timing, DST
  logic, the NTP client's maths, and selected Wi-Fi/provisioning behavior.
- `images/` contains scope and spectrum screenshots referenced below.

## How It Works

This section is a walk-through for anyone new to the project. The code comments go into more
detail, starting from the comment at the top of `main/main.c`.

**WWVB in one paragraph.** WWVB is a NIST radio station in Colorado that broadcasts the time on a
60 kHz carrier. Every second it lowers the carrier at the start of the second and raises it again
later in the second. How long it stays low is one symbol: 0.2 s for a `0`, 0.5 s for a `1`, and
0.8 s for a marker (`M`). One minute of 60 symbols is a frame that gives the UTC minute, hour, day
of the year, year and daylight-saving flags. A radio-controlled clock times the low periods to
read the frame. This firmware makes the same signal locally, on one GPIO pin with a coil acting
as a small antenna.

**At start-up** (`app_main()` in `main/main.c`):

1. Connect to Wi-Fi. On the first boot there are no credentials yet, so the board advertises over
   Bluetooth LE and waits for Espressif's provisioning app to send them (see
   [Wi-Fi Provisioning](#wi-fi-provisioning)). They are saved in flash for later boots.
2. Start the NTP client (`main/ntp_client.c`). It asks an internet time server for the time and
   sets the ESP32's clock ("system time") to UTC. The status LED blinks fast until it has.
3. At the first sync, start transmitting at the next whole second. The LED changes to a slow
   heartbeat.

**Every second** (the second tick, `SecondTick_Callback()`):

1. A one-shot timer fires at the start of each second of system time. It re-arms itself for the
   next second straight away.
2. It works out which second of the minute this is (0-59) and looks up that second's symbol in the
   current minute's frame.
3. It drops the carrier and starts a second timer, which raises the carrier again after 0.2, 0.5 or
   0.8 s (`CarrierRestore_Callback()`).

**Every minute:** at second 30, a background task (`FrameBuilderTask()`) builds the next minute's
frame in a spare buffer; at second 0 the tick swaps it in. At second 59 the firmware logs a
[`HEALTH` line](#the-health-log-line).

**Keeping the time right.** The ESP32's clock comes from a crystal that runs a few parts per
million (ppm) fast or slow, which would add up to tens of milliseconds an hour. The NTP client
asks the server again every 64 s, picks the most trustworthy of its recent replies (the one with
the shortest network round trip), and also learns the crystal's error so it can correct the clock
between replies. See [Second timing](#second-timing) for how and how well.

**The carrier.** The 60 kHz square wave comes from the ESP32's LEDC peripheral, a hardware PWM
generator that runs on its own once set up. The firmware only switches it between 50% duty (full
carrier) and 0% (output held low). See [Measuring the carrier frequency](#measuring-the-carrier-frequency).

Some terms used below:

- **UTC:** Coordinated Universal Time, the time scale WWVB sends. Clocks add their own time zone.
- **NTP / SNTP:** Network Time Protocol, and its simple form used by clients like this one.
- **System time:** the ESP32's time of day, read with `gettimeofday()` and set by the NTP client.
- **esp_timer:** ESP-IDF's microsecond timer, counting from boot. It never jumps when system time
  is corrected, so the firmware uses it to measure intervals.
- **ppm / ppb:** parts per million / billion. 1 ppm is 3.6 ms an hour.
- **Slot:** the second of the minute (0-59), and so the position of a symbol in the frame.

## What The Firmware Does

- Uses Espressif network provisioning over BLE with `NETWORK_PROV_SECURITY_1`.
- Advertises with a provisioning service name in the form `PROV_XXXXXX`, derived from STA MAC bytes 3 through 5.
- Waits for Wi-Fi before starting SNTP.
- Uses `CONFIG_WWVB_NTP_SERVER` as the SNTP host, with its own SNTP client: a burst of 8 requests
  2 s apart until the first sync, then one request every `CONFIG_WWVB_NTP_POLL_SECONDS` (64 s). It
  sets the clock from the recent reply with the shortest round trip (see
  [Second timing](#second-timing)).
- Turns Wi-Fi power save off once provisioning has released Bluetooth, so NTP replies aren't held
  by the access point (`CONFIG_WWVB_WIFI_POWER_SAVE_OFF`, on by default).
- Starts transmission at the next whole second after the first SNTP synchronization, mid-minute if
  need be. Later SNTP resyncs only correct system time; they don't touch the timers or frames.
- Re-arms the second tick every second for the next whole second of system time, and takes the slot
  from the time itself (`second % 60`), so the transmitted seconds stay on UTC and a resync can't
  shift or corrupt the frame (see [Second timing](#second-timing)).
- Builds each 60-symbol frame for an explicit UTC minute: the next minute's frame is built at
  slot 30 and swapped in at slot `0`. If no frame is ready for the current minute (at start-up, or
  after a large clock step), the tick builds one on the spot.
- Drives the WWVB carrier with ESP-IDF LEDC PWM on `CONFIG_WWVB_OUTPUT_GPIO`.
- Can optionally transmit only in a nightly window and for a while after boot, to leave the real
  WWVB signal clear for neighbours' clocks the rest of the time (off by default, see
  [Transmit window](#transmit-window-neighbour-courtesy)).
- Holds the output low (duty `0`) for the reduced-carrier part of each symbol, then restores 50% duty
  (duty `1` at 1-bit resolution). The output is never floated, so a coil can't kick back.
- Can optionally add the phase-modulated time code (experimental, off by default,
  `CONFIG_WWVB_PHASE_MODULATION`): the carrier comes back each second either in phase or inverted
  (see [Phase modulation (experimental)](#phase-modulation-experimental)).
- Emits `HEALTH` log lines once per minute with frame, timing, Wi-Fi, and SNTP counters.
- Prints `0`, `1`, and `M` once per second because `WWVBDEBUG` is enabled in `main/main.c` as checked in.

## WWVB Encoding Implemented Here

The encoder writes a 60-slot frame with these fields:

- Marker slots: `0, 9, 19, 29, 39, 49, 59`
- Minute slots: `1, 2, 3, 5, 6, 7, 8`
- Hour slots: `12, 13, 15, 16, 17, 18`
- Day-of-year slots: `22, 23, 25, 26, 27, 28, 30, 31, 32, 33`
- Year slots: `45, 46, 47, 48, 50, 51, 52, 53`
- Leap-year slot: `55`
- Leap-second slot: `56`
- DST slots: `57, 58`

Behavior currently implemented in code:

- Symbol `0`: carrier suppressed for `200 ms`
- Symbol `1`: carrier suppressed for `500 ms`
- Marker `M`: carrier suppressed for `800 ms`
- DUT1 is always sent as +0.0 s: sign slots `36, 37, 38` as `101` (positive; `000` isn't a valid
  sign) and magnitude slots `40, 41, 42, 43` as `0`
- Leap second is always encoded as `false`
- DST bits follow NIST SP 432: bit 57 is the DST status at the end of the frame's UTC day and
  bit 58 the status at its start, so the US change days are sent as `10` (DST begins today) and
  `01` (DST ends today). They are driven from `calculateDSTDays()`, `isDaylightSavingTime()` and
  `isDstAtStartOfUtcDay()` in `main/main.c`

## Phase modulation (experimental)

> [!WARNING]
> Experimental, **off by default**, and **not yet verified with a phase-modulation receiver**.
> Everything below has been checked against the NIST format on the bench, but an ES100-based clock
> hasn't locked to it yet.

**Turning it on.** `sdkconfig.pm.defaults` turns on `CONFIG_WWVB_PHASE_MODULATION`. Layer it on the
normal defaults, in its own build folder so your standard `build/` and `sdkconfig` stay amplitude-only:

```bash
idf.py -B build-pm -D SDKCONFIG=build-pm/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.pm.defaults" build
idf.py -B build-pm -p COM3 flash monitor
```

Or enable "Phase-modulated time code" in `idf.py menuconfig`. At boot the firmware logs which code it
sends: a `PM` warning when phase modulation is on, and an `Amplitude time code only` line when it's
off. Flash the standard build again with `idf.py -p COM3 flash`.

Since 2012 WWVB also carries a phase-modulated time code, described in NIST's
[Enhanced WWVB Broadcast Format](https://www.nist.gov/document/nist-enhanced-wwvb-broadcast-format-101-2013-11-06pdf)
(Rev 1.01, 2013). Each second carries one bit as binary phase-shift keying: `0` leaves the carrier as it is and
`1` inverts it. Clocks built on the Everset ES100 receiver use this code. Amplitude-only clocks ignore
the phase, so the amplitude code is unchanged.

**How it's generated.** The carrier comes from LEDC at 1-bit resolution, high for one of the two
counts in each cycle. Moving the start of the high half (the LEDC `hpoint`) from count 0 to count 1
inverts the carrier at the same frequency. The restore timer, which brings the carrier back to full
power each second, sets the second's phase as it does so. NIST puts the phase change 100 ms into the
second, which is always inside our carrier-off period (200, 500 or 800 ms). The receiver reads the
phase from the full-power part, so changing it while the carrier is off gives a clean flip on the
same pin and antenna, with no transient in the coil.

**What's sent.** `encodePhaseFrame()` in `main/wwvb_codec.c` builds the one-minute time frame
(Table 1 of the NIST document) for the same minute as the amplitude frame:

- Slots `0-12`: the time-frame sync word `0011101101000`
- Slots `13-17`: five Hamming parity bits over the time word
- Slots `18-28, 30-38, 40-46`: the minute count since 2000-01-01 00:00 UTC, most significant bit
  first; its lowest bit is repeated in slot `19`
- Slots `47-48, 50-52`: DST state, from the same day-start and day-end flags as amplitude bits 57
  and 58, with no leap second scheduled
- Slot `49`: NIST notice bit, always `0`
- Slots `53-58`: next DST change `011011`: 2 AM on the 2nd Sunday of March, or the 1st Sunday of
  November when DST is on
- Slots `29`, `39` (reserved) and `59`: `0`

**What isn't sent.**

- The 6-minute extended frames that WWVB sends at XX:10 and XX:40 UTC for weak-signal reception.
  This firmware sends a normal one-minute frame every minute instead.
- Message frames.

**Differences from the real broadcast that might matter to an ES100:**

- WWVB drops its carrier by 17 dB for the low part of each second; this firmware turns it off
  completely. NIST tells receivers to read the phase only from the full-power part, so this should
  be fine.
- The carrier runs about 12 ppm low in normal running, at 59,999.27 Hz: the LEDC divider's −2 ppm
  plus the board's crystal, which runs about 10 ppm slow while Wi-Fi is on (see
  [Expected readings](#expected-readings)). The ES100's own crystal is specified to ±30 ppm, so it
  must already handle that much apparent offset.
- The ES100 overloads above 0.1 Vrms at its antenna input, so keep it a little way from the coil.

**How it's been checked:**

- Unit tests: the encoder reproduces the NIST worked example (Table 10, 4 July 2012 17:30 UTC) bit
  for bit, apart from the reserved bit 39, which NIST sets arbitrarily. They also cover the parity,
  the four DST states, and the restore timer applying each second's phase.
- Bench, phase flip: an HP 3325B locked to a GPS-disciplined 10 MHz reference supplied a true
  60 kHz on scope CH3, and the coil carrier's phase was measured against it every second. A test
  build alternating the phase gave a 183.6° flip with no change in amplitude.
- Bench, one full minute on air (2026-12-08 00:59 UTC): the coil signal was captured for the whole
  minute. The amplitude code was read from the length of each carrier-off period, and the phase code
  from the carrier's phase in each second's full-power part, against the 3325B reference. Both
  matched independent encoders written from the NIST documents, with no bit errors, and the phase
  code's time word read back as 00:59 UTC. Every second's phase step was within 28° of 0° or 180°.
- **Not yet done:** reception by an ES100 module or an ES100-based clock. Until that works, treat
  this as unverified.

## Configuration

Project-specific configuration is exposed through `idf.py menuconfig` using symbols defined in `main/Kconfig`:

- `CONFIG_WWVB_WIFI_POP`
- `CONFIG_WWVB_NTP_SERVER`
- `CONFIG_WWVB_NTP_POLL_SECONDS`
- `CONFIG_WWVB_WIFI_POWER_SAVE_OFF`
- `CONFIG_WWVB_OUTPUT_GPIO`
- `CONFIG_WWVB_STATUS_LED_GPIO`
- `CONFIG_WWVB_STATUS_LED_BLINK_HZ`
- `CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE`
- `CONFIG_WWVB_STATUS_HEARTBEAT_HZ`
- `CONFIG_WWVB_CARRIER_FREQ_HZ`
- `CONFIG_WWVB_CARRIER_TEST`
- `CONFIG_WWVB_PHASE_MODULATION` (experimental, see [Phase modulation (experimental)](#phase-modulation-experimental))
- `CONFIG_WWVB_WIFI_RETRY_LIMIT`
- `CONFIG_WWVB_TX_WINDOW_ENABLE`, with `CONFIG_WWVB_TX_WINDOW_TZ`, `CONFIG_WWVB_TX_WINDOW_START`,
  `CONFIG_WWVB_TX_WINDOW_END`, `CONFIG_WWVB_TX_ON_DEMAND_MINUTES` and
  `CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS` (see [Transmit window](#transmit-window-neighbour-courtesy))

Default values from `main/Kconfig`:

- PoP: `abcd1234`
- NTP server: `pool.ntp.org`
- Seconds between NTP requests once in sync: `64` (keep it at 64 or more for public servers)
- Wi-Fi power save off: `yes`
- WWVB output GPIO: `26`
- Status LED GPIO: `13`
- Status LED wait-for-sync blink rate: `8 Hz`
- Status LED heartbeat enabled: `yes`
- Status LED heartbeat rate: `1 Hz`
- Carrier frequency: `60000 Hz`
- Continuous-carrier test mode: `off` (see [Measuring the carrier frequency](#measuring-the-carrier-frequency))
- Phase-modulated time code: `off` (experimental; `sdkconfig.pm.defaults` turns it on, see
  [Phase modulation (experimental)](#phase-modulation-experimental))
- Quick Wi-Fi reconnect attempts: `10`

For example, you can override these defaults in your project's `sdkconfig` with:

- `CONFIG_WWVB_STATUS_LED_BLINK_HZ=25`
- `CONFIG_WWVB_STATUS_HEARTBEAT_HZ=10`
- `CONFIG_WWVB_WIFI_RETRY_LIMIT=20`

Other configuration details that are hardcoded in source:

- The NTP client's boot burst (8 requests 2 s apart), reply timeout (`1 s`) and filter size (the last
  `8` replies) are set in `main/ntp_client.c` and `main/ntp_math.h`.
- The crystal frequency correction's time constant (10 minutes to 1 hour), step threshold
  (128 ms) and limit (±500 ppm) are set in `main/ntp_math.h`.
- `WWVBDEBUG`, defined at the top of `main/main.c`, prints each symbol as it is sent and the time
  at the end of each minute. Comment it out for a quieter log.
- After the quick reconnect attempts, Wi-Fi reconnects with a delay doubling from 5 s to 5 minutes
  (`WIFI_BACKOFF_FIRST_MS` and `WIFI_BACKOFF_MAX_MS` in `main/main.c`).
- The next minute's frame is built from second 30 (`WWVB_BUILD_NEXT_FRAME_SLOT` in `main/main.c`).
- The LEDC duty resolution is `1-bit`, clocked from the 80 MHz APB clock (see [Expected readings](#expected-readings)).
- The provisioning BLE service UUID is set in `main/main.c`.

Configure the application with:

```bash
idf.py menuconfig
```

For production use, change `CONFIG_WWVB_WIFI_POP` from the default value. If `WWVBDEBUG` is
commented out in `main/main.c`, the build prints a reminder to do so. The preprocessor can't compare
strings, so the reminder appears whether or not the PoP has been changed.

## Build

This repository is an ESP-IDF project, currently built and tested with ESP-IDF v6.1.1
(`idf >= 5.1` is declared in `main/idf_component.yml`).
Both the firmware and test projects declare `espressif/network_provisioning` as a
managed dependency; ESP-IDF downloads it automatically during configuration.
This replaces the built-in `wifi_provisioning` component removed in ESP-IDF 6.

`sdkconfig` is not committed. Both projects carry an `sdkconfig.defaults` that sets:

- 4MB flash (Adafruit Huzzah32 / ESP32-WROOM-32).
- The partition table: the firmware uses the custom `partitions.csv` (2MB factory app);
  the test project uses ESP-IDF's "single app (large)" table. The BLE provisioning build
  (~1.3MB) does not fit the default 1MB app partition.
- Bluetooth, Bluedroid, BLE, and protocomm Security 1 (Security 1 is disabled by default in ESP-IDF 6).

Defaults only apply when `sdkconfig` is generated, so if you already have an `sdkconfig`,
delete it (or run `idf.py fullclean` and remove it) to pick them up, or set the options in `menuconfig`.

Build the firmware from the repository root:

```bash
idf.py build
```

In VS Code with the ESP-IDF extension, the equivalent workflow is: select the serial port, build, flash, and open the monitor.

## Deployment

For this project, deployment means flashing the firmware to an ESP32 board.

Flash and monitor:

```bash
idf.py -p COM3 flash monitor
```

Replace `COM3` with the correct serial port for your system.

First boot behavior:

- If the device is not provisioned, it starts BLE provisioning.
- After credentials are received and provisioning ends, it connects as a Wi-Fi station.
- After Wi-Fi connects, it starts the NTP client, which sends 8 requests 2 s apart.
- About 15 s later it sets the clock from the reply with the shortest round trip and starts
  transmission at the next whole second.

To clear saved provisioning data and start over:

```bash
idf.py -p COM3 erase-flash
idf.py -p COM3 flash monitor
```

## Wi-Fi Provisioning

When unprovisioned, the device starts BLE provisioning with:

- Security mode: `NETWORK_PROV_SECURITY_1`
- PoP: `CONFIG_WWVB_WIFI_POP`
- Service name format: `PROV_XXXXXX`

Provisioning flow:

1. Boot the device with erased or uninitialized storage.
2. Open Espressif's BLE provisioning app.
3. Connect to the `PROV_XXXXXX` device.
4. Enter the configured PoP.
5. Provide Wi-Fi credentials.

If provisioning succeeds, the device deinitializes the provisioning manager and attempts to connect to the configured access point.

## Testing

Tests live under `test/` as a separate ESP-IDF Unity project.

What exists in the codebase today:

- `test/main/test_main.c` is the test app's entry point and holds the frame-encoding tests for
  `main/wwvb_codec.c`.
- `test/main/main_under_test.c` includes `main/main.c` directly with macro-based test doubles for timers, GPIO, LEDC, task notify, Wi-Fi, and event groups.
- `test/main/test_ntp.c` tests the NTP packet handling and sample filter in `main/ntp_math.c`.
- There are `78` `TEST_CASE(...)` definitions across those three files, 8 of them for the
  phase-modulated time code (tagged `[pm]`) and 16 for NTP (tagged `[ntp]`, 6 of those for the
  crystal frequency correction, `[freq]`).
- `test/sdkconfig.defaults` turns on `CONFIG_WWVB_TX_WINDOW_ENABLE` and
  `CONFIG_WWVB_PHASE_MODULATION` so the transmit-window and phase-modulation code is built and
  tested, although both are off by default in the firmware.
- The test app starts `unity_run_menu()`, so the runner is interactive over the serial console.

Build and run the test project:

```bash
cd test
idf.py build
idf.py -p COM3 flash monitor
```

At the Unity menu, enter `*` to run all tests.

Coverage areas in the current tests:

- WWVB BCD encoding helpers
- Minute, hour, day-of-year, and year bit placement
- Marker and reserved slot handling
- Leap-year, leap-second, and DST control bits
- DST boundary calculations across multiple years
- `BuildWWVBFrame()` rollover behavior
- `SecondTick_Callback()` symbol timing, re-arming to the next whole second, slot taken from system time,
  frame swap or rebuild at the minute boundary (including a tick a few ms early), and duplicate ticks
- `SNTP_callback()` first sync, a resync before the first tick, and a mid-minute resync that leaves
  the slot sequence unchanged
- NTP requests and replies: the request format, timestamp conversion (including the 2036 NTP era
  rollover), rejecting bad, stale and kiss-o'-death replies, the RFC 4330 offset and round trip,
  picking the best of the recent samples, and the crystal frequency correction (learning a 12 ppm
  error, averaging out noisy samples, treating a large jump as a step, and the frequency limit)
- The transmit window: wrap past midnight and its edges, daylight saving time, the on-demand period
  after boot, a stale SNTP sync, and the tick holding the carrier off while keeping the frames in step
- Provisioning service name formatting
- Selected Wi-Fi event handler state transitions and retry behavior, and Wi-Fi power save being
  turned off only once provisioning has released Bluetooth

## Second timing

Each WWVB second starts when the carrier drops. The firmware keeps those drops on the UTC second
like this:

- The second tick is a one-shot `esp_timer` that re-arms itself every second, for the next whole
  second of system time (`gettimeofday()`). It never free-runs on the board crystal, so it can't
  drift away from UTC between SNTP syncs.
- The tick works out which second it's for by rounding system time to the nearest whole second, and
  takes the slot as `second % 60`. A tick a few ms early or late still sends the right symbol, and
  after an SNTP resync moves the clock, the next tick simply lands on the corrected second. A tick
  that maps to a second already sent (the clock stepped back) is skipped.
- System time comes from the firmware's own SNTP client (`main/ntp_client.c`), not lwIP's. Each
  reply gives the RFC 4330 offset, which corrects for network delay but is wrong by half the
  difference between the uplink and downlink delay. Over Wi-Fi that difference is sometimes large,
  and it shows up as a long round trip. So the client keeps the last 8 replies and sets the clock
  from the one whose error can be largest by the least: half its round trip, plus 15 ppm of drift
  for each second since it was taken. Until the first sync it sends 8 requests 2 s apart (as ntpd's
  `iburst`); after that, one every `CONFIG_WWVB_NTP_POLL_SECONDS` (64 s). It sets the clock only
  from a reply newer than the last one it used.
- The client also corrects for the board crystal's frequency error, so system time doesn't drift
  between replies. Each time it uses a reply, the difference between the reply and its clock model
  is the drift since the last one (plus a few ms of network noise); it adds that drift divided by a
  time constant to its frequency estimate. The time constant is the time since the first sync, kept
  between 10 minutes and 1 hour, so the estimate is rough at first and settles within about an
  hour, while the noise in each reply mostly cancels out. Between replies the client puts system
  time back on the model once a second, a step of about 10 µs at this board's 10 ppm error. (ESP-IDF's
  `adjtime()` can't set a frequency: it only slews at a fixed 1/64 rate.)
- Wi-Fi power save is off once provisioning is done (`CONFIG_WWVB_WIFI_POWER_SAVE_OFF`). In
  modem-sleep the access point holds the reply until the station next wakes, which delays it in one
  direction only.

Every NTP reply is logged as `NTP reply: rtt N us, clock N us from it` (how far system time was
from that reply), and each reply the client uses to set the clock as
`Clock was N us from the reply; crystal correction now N ppb`.

### The HEALTH log line

Once a minute, at second 59, the firmware logs a `HEALTH` line. For example, 73 minutes after boot:

```text
HEALTH: Up:4408 sec|Frm:gen=75 sw=73 rebuilt=1 genAge=29001ms swAge=59002ms|Tick:last=999955us maxJit=9810us off=112us maxOff=9971us dup=0|Min:last=59999383us maxDrift=10302us|WiFi:dis=0 con=1 st=2|SNTP:syn=22 step=-3325us rtt=77925us freq=+10167ppb
```

| Field | Meaning | Healthy value |
|---|---|---|
| `Up` | Seconds since boot | |
| `Frm:gen` | Frames built, in the background or at the tick | Goes up by one a minute |
| `Frm:sw` | Frames swapped in at second 0 | Goes up by one a minute |
| `Frm:rebuilt` | Frames built at the tick because none was ready | `1` (the start-up frame) |
| `Frm:genAge`, `swAge` | Milliseconds since the last frame build and swap | About 29,000 and 59,000 |
| `Tick:last` | Time between the last two ticks, on the esp_timer clock | About 1,000,000 us |
| `Tick:maxJit` | Largest difference of that from 1 s since boot, including SNTP steps | Up to about 10 ms |
| `Tick:off`, `maxOff` | How late (negative: early) the last and the worst tick ran against system time | Under 1 ms for `off` |
| `Tick:dup` | Ticks skipped because their second had already been sent (the clock stepped back) | `0` |
| `Min:last`, `maxDrift` | Time between the last two second-0 ticks, and its largest difference from 60 s | About 60,000,000 us |
| `WiFi:dis`, `con` | Wi-Fi disconnects and connections since boot | |
| `WiFi:st` | Wi-Fi state: 0 disconnected, 1 connecting, 2 connected | `2` |
| `SNTP:syn` | Times the NTP client has set the clock | Goes up every few minutes |
| `SNTP:step` | How far the last of those moved system time | Up to about 10 ms |
| `SNTP:rtt` | Network round trip of the NTP reply it used | Tens of ms |
| `SNTP:freq` | Crystal correction in parts per billion, positive when the board clock runs slow | Settles within the first hour, then moves by a ppm or two |

The esp_timer periods (`Tick:last`, `Min:last`) differ slightly from 1 s and 60 s even when all is
well. That's because they are measured on the uncorrected crystal while the ticks follow system
time.

### Measured against GPS

Measured with a Z3805A GPSDO's 1 PPS output on a second scope channel (through a 50 Ω
feedthrough), triggering on the PPS and timing the carrier drop on the coil. Negative means the
WWVB second started before the GPS second.

| Firmware | Carrier drop vs GPS second |
|---|---|
| Before #72: free-running 1 s timer, phase set once at the first sync | +47 ms |
| Re-armed tick, SNTP without delay compensation | +9.5 ms, +8.9 ms |
| Re-armed tick, lwIP SNTP with delay compensation | −7.9, −5.5, −1.5, −4.4 ms; on later boots −15.6 and −26.6 ms |
| Own SNTP client, shortest round trip of the last 8, power save off | 4 boots, 6 min each: −7.4, −2.2, −1.4, +2.3 ms average; all readings −9.4 to +4.2 ms |
| Own SNTP client plus crystal frequency correction (current) | 1 boot, 75 min: −1.3 ms average after the first 10 min (standard deviation 2.5 ms); all readings −6.0 to +5.2 ms |

![Carrier drop 23 ms before the GPS PPS edge, at 5 ms/div](images/WWVBDropVsPPS.png)

*One second's carrier drop against GPS at 5 ms/div. The scope triggers on the PPS edge (CH2,
cyan); the carrier on the coil (CH1, yellow) stops about 23 ms before it, so on this boot each
WWVB second started 23 ms early.*


- The tick itself runs 0.13–0.17 ms after the whole second of system time, so almost all of the
  remaining error is in system time, which comes from SNTP over Wi-Fi.
- With lwIP's SNTP client the second always started early, by 1.5 to 27 ms depending on the boot.
  Logging lwIP's timestamps showed why. The first delay-compensated sync after boot usually had a
  request that took 100–230 ms longer to reach the server than the reply took to come back, which
  set the clock 40–60 ms ahead. lwIP uses each reply on its own and can't tell a bad one from a good
  one. Wi-Fi modem sleep added scatter of its own: forcing a sync every 20 s, each one set the clock
  somewhere from −29 to +73 ms with power save on, and −11 to +14 ms with it off.
- The bad replies all had long round trips, which is what the firmware's own client filters on. In
  the four boots in the table, the boot bursts included replies at 200–337 ms round trip and the
  client used the shortest instead (74–184 ms, depending on which pool server it drew). Later
  replies that would have moved the clock by up to 19 ms were skipped for the same reason.
- Without the crystal correction the clock drifted with the board crystal between replies, about
  +10 to +12 ppm here (the drop moved later by 0.6–0.7 ms a minute). With it, over a 75-minute run,
  the drift between the replies the client used was a median 0.07 ms a minute (never more than
  0.18 ms a minute) once the first correction was in, about 10 minutes after boot, and the trend
  over the whole run was +0.02 ms a minute. The estimate settled around +10 ppm, moving between
  +8.3 and +13.5 ppm with the network noise in each reply.
- What is left is that noise. Each reply the client uses still moves the clock by its own error,
  −9.8 to +7.6 ms in that run, so the second jumps by a few ms at a resync and then holds steady.
- With lwIP and the resync interval cut to 15 s for testing, every frame decoded correctly over 13
  resyncs, and no second was skipped or sent twice.
- A radio-controlled clock only resolves whole seconds, so any of these errors is invisible on the
  clock.

To repeat the measurement, trigger the scope on the PPS rising edge, set 2 ms/div with the trigger
at the centre, and read where the carrier drops. Peak-detect acquisition shows the carrier envelope
cleanly at slow timebases.

## On-air frame check

The serial log shows the frame the firmware means to send. To check what actually reaches the coil,
two full minutes were captured from the coil with the GPS 1 PPS on a second channel. Each second was
classified by how long the carrier was off, and the result was compared bit for bit with a WWVB frame
generated for the same UTC minutes, independently of the firmware's encoder. The capture was one
120 s single-shot acquisition on a DS1104Z, at 10 s/div and 50 kSa/s, triggered on the PPS at second
`:00`.

Result on 2026-12-07: all 60 bits of both frames match, with exactly one carrier-off period in every
second and none missing.

| Minute (UTC) | On air | Decodes as |
|---|---|---|
| 23:06 | `M00000110M001000011M001100100M000100101M000000010M011000000M` | 23:06, day 341, year 26, DUT1 +0.0 s, not a leap year, no leap second, standard time |
| 23:07 | `M00000111M001000011M001100100M000100101M000000010M011000000M` | 23:07, day 341, year 26, DUT1 +0.0 s, not a leap year, no leap second, standard time |

| Symbol | Count | Carrier off for |
|---|---|---|
| `0` | 77 | 200.0–200.6 ms |
| `1` | 29 | 500.0–501.1 ms |
| Marker | 14 | 800.0–801.0 ms |

![One full WWVB minute on the coil, 5 s/div](images/WWVBFullMinute.png)

*One minute at 5 s/div, starting at second `:00`. CH1 (yellow) is the coil voltage: each gap is the
reduced-carrier part of a second, and the widest gaps, every 10 s, are the markers at slots 0, 9, 19,
29, 39, 49 and 59. CH2 (cyan) is the GPS 1 PPS.*

![The minute boundary, 1 s/div](images/WWVBMinuteBoundary.png)

*The start of minute 23:13 UTC at 1 s/div, triggered on the PPS for second `:00` (orange T). From
the left: slot 58 (a `0`, 200 ms off), then the double marker (slots 59 and 0, 800 ms each) that
marks the start of a minute, then slots 1 to 8 carrying the minute, `001` `0` `0011` = 13.*

## Transmit window (neighbour courtesy)

The local 60 kHz carrier doesn't stop at your clock. While it's on, any radio-controlled clock
nearby hears it instead of the real WWVB broadcast from Fort Collins, and if it were ever wrong
every clock in range would follow it. Radio-controlled clocks only listen for a few minutes a day,
usually in the early hours when reception is best, so the carrier doesn't need to be on all day.

`CONFIG_WWVB_TX_WINDOW_ENABLE` (off by default) limits when the carrier is on. With it enabled, the
firmware transmits only:

- **In the window:** from `CONFIG_WWVB_TX_WINDOW_START` to `CONFIG_WWVB_TX_WINDOW_END` local time,
  given as HHMM (default `2355` to `430`, 23:55 to 04:30). The window may wrap past midnight. Equal
  start and end mean all day. Check your clock's manual for when it tries to sync.
- **On demand:** for `CONFIG_WWVB_TX_ON_DEMAND_MINUTES` after boot (default 15), whatever the
  time. Press reset to sync a clock now, for example after changing its batteries. `0` turns this off.
- **While the time is good:** only if the last SNTP sync is less than
  `CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS` old (default 24). If Wi-Fi or the NTP server is down for longer
  than that, it stops rather than send time that may have drifted, and starts again after the next sync.

`CONFIG_WWVB_TX_WINDOW_TZ` is a POSIX TZ string used only to place the window in local time. The
time code itself is always UTC. Examples:

| Zone | TZ string |
|---|---|
| US Pacific (default) | `PST8PDT,M3.2.0,M11.1.0` |
| US Mountain | `MST7MDT,M3.2.0,M11.1.0` |
| Arizona | `MST7` |
| US Central | `CST6CDT,M3.2.0,M11.1.0` |
| US Eastern | `EST5EDT,M3.2.0,M11.1.0` |

Outside the window the output pin is held low (driven, not floating). The second tick and the frames
keep running, so transmission picks up on the right second when the window opens, and the `HEALTH`
lines carry on every minute. The serial log shows `Outside transmit window, carrier held off` and
`Transmit window open, carrier on` when it changes.

## Measuring the carrier frequency

The normal firmware keys the carrier off for 0.2, 0.5 or 0.8 s every second, and holds it off
until the first SNTP sync. A reciprocal counter sees those gaps as dead time inside its gate, so
it reads low or unstable. `CONFIG_WWVB_CARRIER_TEST` builds firmware that outputs a continuous,
unkeyed 50% duty carrier instead, and never starts Wi-Fi, provisioning, SNTP or WWVB framing.

In test mode the status LED stays solidly on, the boot log shows a `CARRIER TEST MODE` warning, and
the build prints a compile-time warning, so a test build isn't mistaken for a working transmitter.

### Build and flash the test firmware

`sdkconfig.carrier_test.defaults` turns the option on. Build it in its own folder so your normal
`build/` and `sdkconfig` are untouched:

```bash
idf.py -B build-carrier-test -D SDKCONFIG=build-carrier-test/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.carrier_test.defaults" build
idf.py -B build-carrier-test -p COM3 flash monitor
```

Flash the normal firmware again afterwards with `idf.py -p COM3 flash`. Alternatively, enable
"Continuous carrier for frequency measurement" in `idf.py menuconfig` and turn it off again when done.

### Hookup

- **Reference:** a GPSDO 10 MHz output (for example a Z3805A) into the counter's rear-panel
  **Ext Ref In**. Set the reference oscillator to External, or Auto, which switches over when it
  detects the signal.
- **Signal:** **GPIO26** (labelled **A0** on the Huzzah32) to **Channel 1**, with ground to the
  ESP32 **GND**. Measure at the GPIO, not across the coil, because coil ringing can double-trigger
  the counter. Disconnect the coil for the cleanest reading.

### HP 53131A settings

- **Function:** Freq 1.
- **Input:** DC coupling, 1 MΩ, ×1 attenuation (×10 with a 10× probe).
- **Filter:** 100 kHz low-pass filter on. Without it the counter triggers on the fast ringing at
  each edge: frequency still reads correctly, but duty cycle, pulse width and totalize readings are
  wrong (for example 0.24% duty and 60,142 counts in 1 s, instead of about 50% and 59,999).
- **Trigger:** auto, 50%.
- **Gate time:** 1 s, or 10 s for more digits.

Let the board warm up for a few minutes before taking a final reading.

### Expected readings

The LEDC clock divider is fixed point in 1/256 steps, so the output can only land near 60 kHz. The
firmware uses 1-bit duty resolution from the 80 MHz APB clock, which gets closest:

| LEDC setting | Divider | Calculated | Measured (Huzzah32) |
|---|---|---|---|
| 1-bit, APB 80 MHz (current) | 666 + 171/256 | 59,999.88 Hz | 59,999.60 to 59,999.68 Hz (test build), 59,999.27 Hz (normal build) |
| 1-bit, `LEDC_AUTO_CLK` (picks the 1 MHz REF_TICK) | 8 + 85/256 | 60,009.38 Hz | 60,009.117 Hz |
| 8-bit, APB 80 MHz (before #72) | 5 + 53/256 | 60,015.00 Hz | 60,014.747 Hz |

- On top of the calculated value, add the board crystal's error, typically ±10–20 ppm (about
  ±0.6–1.2 Hz).
- Measured on an HP 53131A with a 10 s gate. The current 1-bit row's test build figures were
  measured against a Z3805A GPSDO reference at several times on 2026-12-07. The normal build figure
  was measured with an oscilloscope on 2026-12-08 (see below), because the counter can't read a
  keyed carrier. The other two rows are single readings on the counter's internal oven timebase
  (option 010), which agreed with the GPSDO to better than 0.01 ppm, so those readings need no
  correction.
- The difference from the calculated value is the Huzzah32's 40 MHz crystal, and it depends on
  whether the Wi-Fi radio is on. On this board, measured on 2026-12-08:
  - In the carrier test build, where the radio is never on, the crystal runs about 4.4 ppm slow. On
    2026-12-07 it ranged from 3.4 to 4.7 ppm slow.
  - In the normal build, where the radio is on all the time, it runs 10.2 ppm slow.
  - Switching between the two builds, most of the 6 ppm change came within a minute or two. About
    1 ppm more followed over the next 10 minutes.
  - This fits the board warming up while the radio is on. It hasn't been proved: the radio could
    also be pulling the oscillator electrically.
- The figure also wanders by about 0.5 ppm (30 mHz) over ten minutes. Quote a ppm figure together
  with when it was taken, which build was running, and how long after boot.
- The same crystal times the firmware's clock, and the NTP client's frequency correction (`freq` in
  the `HEALTH` line, positive when the clock runs slow) measures it too. In the normal build it
  settles around +10 ppm, which agrees with the carrier. It starts from zero at each boot and had
  reached +7.8 ppm 20 minutes after a reflash. The correction keeps the clock on time whatever the
  radio does to the crystal. The carrier keeps the crystal's error, which is fine for an ES100 (see
  [Phase modulation](#phase-modulation-experimental)).
- To measure the keyed carrier in the normal build, compare it on an oscilloscope with a 60 kHz
  reference, for example a signal generator locked to the GPSDO. Look only at the last 0.2 s of
  each second, where the carrier is always on, and measure how fast the phase difference changes.
  At 60 kHz, 1 ppm is 0.06 Hz, which is 21.6° a second.
- Over 10 consecutive 1 s gates the carrier scattered by 0.55 mHz (1σ, 9 × 10⁻⁹), so a 1 s gate is
  enough for a single reading.
- Don't remove `.clk_cfg = LEDC_USE_APB_CLK` from `Setup60KHzOutput()`. With `LEDC_AUTO_CLK`, the
  ESP32 driver tries REF_TICK first, and at 1-bit resolution that gives a carrier 9 Hz high.
- The LEDC fractional divider alternates between adjacent divisors, so single-period readings
  show about 12.5 ns of jitter. A 1 s gate averages it out.

## Antenna and driver

### Current wiring: coil straight from the GPIO

The prototype has a ferrite rod coil from a clock-receiver kit wired directly from **GPIO26** (A0 on
the Huzzah32) to **GND**, with nothing in series or in parallel. It works over short distances,
but it's a weak transmitter and it stresses the pin.

![Voltage across the coil, 500 mV/div, 5 µs/div](images/CoilVoltageDirectDrive.png)

Measured across the coil with a 10× probe (set the scope channel to 10× as well):

| Parameter | Value |
|---|---|
| Peak-to-peak | 3.2 V |
| High level | +1.48 V, sagging to about +1.0 V by the end of each half cycle |
| Low level | −0.90 V, flat |
| Average | +0.13 V |

- **The pin is pulled below ground.** When the pin switches low, the coil's current keeps flowing
  and drags the pin negative until its protection diode clamps it at about −0.9 V. That's every
  cycle, 60,000 times a second, and well below the −0.3 V minimum the ESP32 datasheet allows on an
  I/O pin.
- **The pin is overloaded when high.** The pin only gets to +1.5 V instead of 3.3 V, so about 2 V is
  lost across its own output transistor. That means a large current, likely at or beyond the pin's
  drive rating.
- **Little of that current radiates.** With no resonating capacitor, the coil current is mostly
  DC plus a small 60 kHz ripple, and only the 60 kHz part produces the field the clock receives.

### Drive options

![Antenna drive options A to D](images/AntennaDriveOptions.png)

*The four hookups, with values for a ~1.5 mH clock-kit coil. Only A's coil voltage has been
measured; all the currents and gains are estimates. Green parts are added; the dashed orange
capacitor is removed. Source: `images/AntennaDriveOptions.svg`. The plan for building and
measuring each one is in issue #74.*

- **A. Today:** the coil straight from GPIO26, as measured above. If the kit's 4.7 nF capacitor is
  fitted across the coil, remove it: in parallel, every edge of the square wave dumps into it
  through the pin.
- **B. No new board:** 33 Ω and a series 4.7 nF C0G capacitor between GPIO26 and the coil. The
  resistor should keep the pin current to about 36 mA, and the series capacitor tunes out the
  coil's reactance, so the pin shouldn't be pulled below ground. About +20 dB, roughly 2× the range.
- **C. Gate driver:** described below. About 0.3 A, +38 dB, roughly 4× the range. No firmware
  change needed.
- **D. H-bridge (DRV8833):** 0.5–1 A from 5–9 V, for a bigger antenna than the kit coil. **Not
  supported by the firmware yet.** It needs a second output (IO25) driven as the inverse of GPIO26,
  and both inputs high (brake) when the carrier is off. Today's off state, GPIO26 low, would leave
  an inverted IO25 high and drive the bridge instead of stopping it.

### Recommended driver (option C)

To fix both problems, drive the coil from a proper driver and series-resonate it at 60 kHz:

- **Driver:** a MOSFET gate driver such as a TC4420 or UCC27524 running from 5 V, fed from
  GPIO26, with 10 µF and 100 nF decoupling at its supply pin. The firmware already holds the output
  low during reduced-carrier periods instead of floating it, so the driver never sees an open input
  while the tank is ringing.
- **Series capacitor:** C = 1 / ((2π × 60 kHz)² × L). For a typical 1.5 mH clock rod that's about
  4.7 nF. Use a C0G/NP0 or polypropylene capacitor rated for **630 V or more**: at resonance the
  coil and capacitor each carry a large voltage, about 170 V at 0.3 A through 1.5 mH.
- **Current:** expect about 0.3 A of 60 kHz current in the coil, against an estimated 2–4 mA for an
  unresonated coil (see #72). That's roughly +38 dB of field and about 4× the range. Don't push a
  kit coil much past 0.3 A, because its fine wire overheats first.
- **Tuning:** with the carrier test firmware running, adjust C (or add small trim capacitors) for
  maximum current. Measure the current as the voltage across a small sense resistor (for example
  1 Ω) in series with the coil, not with a probe across the coil, which sits at a hundred volts or
  more at resonance.

Keep the field small anyway. A strong local 60 kHz carrier also blocks your neighbours' clocks from
receiving the real WWVB broadcast; the [transmit window](#transmit-window-neighbour-courtesy)
limits when it's on.

## Known limitations

- **Phase modulation is experimental, off by default, and unverified.** The standard build sends
  the amplitude code only, so clocks built on the Everset ES100 receiver won't sync to it. The
  optional phase-modulated time code hasn't been decoded by an ES100-based clock yet, so whether
  those clocks will sync to it is unknown. See [Phase modulation (experimental)](#phase-modulation-experimental) for what is sent,
  what isn't, and how it was checked. Clocks that read the amplitude code, which is most consumer
  clocks, ignore the phase.
- **DUT1 and leap seconds:** DUT1 is always sent as +0.0 s and the leap-second warning as `0` (see
  [WWVB Encoding Implemented Here](#wwvb-encoding-implemented-here)). Consumer clocks use neither,
  and leap seconds are due to end by 2035.

## Troubleshooting

### BLE provisioning does not start or does not complete

- Check that the device is not already provisioned. If it is, erase flash and boot again.
- Confirm Bluetooth is enabled on the provisioning device.
- Confirm you are using the same PoP value configured in `CONFIG_WWVB_WIFI_POP`.
- If logs show `Provisioning failed!`, the code currently reports either authentication failure or access point not found.

### Wi-Fi never connects

- Watch for `retry to connect to the AP` messages in the serial log.
- Check SSID and password entered during provisioning.
- Each failed attempt is logged as `connect to the AP fail (reason N)`. The reason is ESP-IDF's
  `wifi_err_reason_t`: for example 201 means the access point wasn't found, and 15 usually means a
  wrong password.
- After `CONFIG_WWVB_WIFI_RETRY_LIMIT` quick attempts (10 by default) the firmware keeps trying,
  logging `Wi-Fi still down, trying again in N s`. The delay doubles from 5 s up to 5 minutes and
  resets once it connects, so the board reconnects by itself after a router reboot or a power cut,
  within 5 minutes of the access point coming back.
- While Wi-Fi is down the firmware keeps transmitting from its own clock, using the crystal
  correction it has learned, without NTP corrections. With the transmit window on, it stops once
  the last sync is older than `CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS`, and starts again after the next
  sync.

### Time never synchronizes

- Check for `got ip:` in the serial log before expecting SNTP to succeed.
- Verify outbound access to the host configured by `CONFIG_WWVB_NTP_SERVER`.
- Each NTP reply is logged as `NTP reply: rtt N us`. If there are none, look for
  `No NTP reply within 1000 ms` or `Could not look up`; the client keeps retrying every few seconds.
- Transmission does not start until the first SNTP synchronization; the log then shows `WWVB transmission starts in N ms`.

### No WWVB output on the GPIO pin

- Verify `CONFIG_WWVB_OUTPUT_GPIO` matches your wiring.
- Verify `CONFIG_WWVB_CARRIER_FREQ_HZ` is set to `60000` if you want nominal WWVB carrier frequency.
- Remember the output duty is intentionally held low until SNTP synchronization completes.
- If `CONFIG_WWVB_TX_WINDOW_ENABLE` is on, the carrier is also held off outside the transmit window
  once the first `CONFIG_WWVB_TX_ON_DEMAND_MINUTES` after boot have passed. Look for
  `Outside transmit window, carrier held off` in the log, or press reset to transmit now.

### The clock does not lock to the local signal

- Confirm the target clock actually receives WWVB at `60 kHz`.
- Move the clock physically close to the ESP32 and coupling hardware.
- Use an oscilloscope or frequency counter to verify the carrier and the `200 ms`, `500 ms`, and `800 ms` pulse timings.
- Check that the minute boundary swap is happening cleanly by looking at the serial debug output and `HEALTH` logs:
  `sw` should go up by one each minute and `rebuilt` should stay at `1` (the start-up frame).

### Serial monitor output is missing or unreadable

- Use the correct serial port.
- Use `115200` baud.
- Close any other program that may already be attached to the port.

## Signal Output Examples

![Scope image showing signal](images/ScopeOutput.png)

![Spectrum analyzer image showing a peak at 60 kHz](images/SAOutput.png)

## More Information

- [NIST WWVB station overview](https://www.nist.gov/pml/time-and-frequency-division/time-distribution/radio-station-wwvb)
- [NIST WWVB time code format](https://www.nist.gov/pml/time-and-frequency-division/time-distribution/radio-station-wwvb/wwvb-time-code-format)
- [NIST radio-controlled clocks and watches overview](https://www.nist.gov/pml/time-and-frequency-division/time-services/radio-controlled-clocks-and-watches)
- [Wikipedia: WWVB](https://en.wikipedia.org/wiki/WWVB)
- [ESP-IDF Programming Guide](https://docs.espressif.com/projects/esp-idf/en/latest/)
