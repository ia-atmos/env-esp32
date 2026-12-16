# ESP32 Atmos API (C version)

The modules of the C version: Atmos programs compiled to C by
[ia-atmos/lang](https://github.com/ia-atmos/lang), over the environment
`env/esp32.atm` and the drivers of `drv/`. For the layers, the build, the
numeric options and the tests on the host, see [env.md](env.md).

A program includes the modules it uses; each module is a global table of
the same name, and only the drivers of the included modules are linked:

```atmos
include "../env/gpio.atm"
include "../env/ir.atm"

gpio.setup(2, "output")
ir.start(15)
val k = await :ir [repeat=false]
gpio.write(2, true)
```

Conventions of every module:

* A function gives `nil`, unless a result is listed.
* An invalid argument, or a failure of ESP-IDF, raises an error with a
  message such as `gpio.write : GPIO pin 34 cannot be used as output`,
  which `catch` takes. A bad field of an options table is named in the
  message (`wifi.connect : expected a number for options.channel`).
* Times (`clock.now`, the `time` of the events, the `duration` of a sleep)
  are in the unit of the clock of the build: microseconds, or milliseconds
  with `ATMOS_CLOCK=ms`. A parameter whose name says a unit (`duration_ms`,
  `glitch_ns`) keeps that unit in every build.
* Every event is a subtag of its module, as `:gpio.change` of `:gpio`.
* When the program ends, also with an error, the environment stops each
  included module that holds a resource: `espnow.stop`, `wifi.stop`,
  `ble.stop`, `preferences.close`, `gpio.unwatch_adc`, `pcnt.stop`,
  `uart.stop` and `ir.stop`.

---

## Table of Contents
* **[1. clock](#1-clock)**: [`clock.now`](#clocknow)
* **[2. gpio](#2-gpio)**
  * [`gpio.setup`](#gpiosetup), [`gpio.read`](#gpioread), [`gpio.write`](#gpiowrite)
  * [`gpio.watch`](#gpiowatch), [`gpio.unwatch`](#gpiounwatch)
  * [`gpio.read_adc`](#gpioread_adc), [`gpio.watch_adc`](#gpiowatch_adc), [`gpio.unwatch_adc`](#gpiounwatch_adc)
  * [`gpio.setup_pwm`](#gpiosetup_pwm), [`gpio.attach_pwm`](#gpioattach_pwm), [`gpio.detach_pwm`](#gpiodetach_pwm), [`gpio.stop_pwm`](#gpiostop_pwm), [`gpio.write_pwm`](#gpiowrite_pwm), [`gpio.fade_pwm`](#gpiofade_pwm)
* **[3. ir](#3-ir)**: [`ir.start`](#irstart), [`ir.stop`](#irstop), [`ir.stats`](#irstats)
* **[4. espnow](#4-espnow)**
  * [`espnow.init`](#espnowinit), [`espnow.stop`](#espnowstop)
  * [`espnow.add_peer`](#espnowadd_peer), [`espnow.send`](#espnowsend)
  * [`espnow.get_mac`](#espnowget_mac), [`espnow.get_channel`](#espnowget_channel), [`espnow.set_channel`](#espnowset_channel)
* **[5. wifi](#5-wifi)**
  * [`wifi.connect`](#wificonnect), [`wifi.disconnect`](#wifidisconnect), [`wifi.stop`](#wifistop)
  * [`wifi.scan`](#wifiscan)
  * [`wifi.start_ap`](#wifistart_ap), [`wifi.stop_ap`](#wifistop_ap)
  * [`wifi.status`](#wifistatus), [`wifi.info`](#wifiinfo), [`wifi.get_mac`](#wifiget_mac), [`wifi.get_channel`](#wifiget_channel)
* **[6. preferences](#6-preferences)**
  * [`preferences.open`](#preferencesopen), [`preferences.close`](#preferencesclose), [`preferences.commit`](#preferencescommit)
  * [`preferences.put_*` / `get_*`](#preferencesput_--get_)
  * [`preferences.is_key`](#preferencesis_key), [`preferences.remove`](#preferencesremove), [`preferences.clear`](#preferencesclear)
* **[7. sleep](#7-sleep)**
  * [`sleep.deep`](#sleepdeep), [`sleep.light`](#sleeplight)
  * [`sleep.cause` / `sleep.causes`](#sleepcause--sleepcauses), [`sleep.wakeup_pins`](#sleepwakeup_pins), [`sleep.reset_reason`](#sleepreset_reason)
  * [`sleep.rtc_*`](#sleeprtc_)
* **[8. ble](#8-ble)**
  * [`ble.start`](#blestart), [`ble.stop`](#blestop)
  * [`ble.advertise`](#bleadvertise), [`ble.stop_advertise`](#blestop_advertise)
  * [`ble.set` / `ble.get`](#bleset--bleget), [`ble.disconnect`](#bledisconnect), [`ble.get_mac`](#bleget_mac)
  * [`ble.scan`](#blescan), [`ble.stop_scan`](#blestop_scan), [`ble.stats`](#blestats)
  * [`ble.connect`](#bleconnect), [`ble.services`](#bleservices), [`ble.read`](#bleread), [`ble.write`](#blewrite), [`ble.subscribe` / `ble.unsubscribe`](#blesubscribe--bleunsubscribe)
* **[9. debug](#9-debug)**: [`debug.meminfo`](#debugmeminfo), [`debug.Mem`](#debugmem), [`debug.Fps`](#debugfps)
* **[10. pcnt](#10-pcnt)**: [`pcnt.setup`](#pcntsetup), [`pcnt.read`](#pcntread), [`pcnt.clear`](#pcntclear), [`pcnt.watch`](#pcntwatch), [`pcnt.unwatch`](#pcntunwatch), [`pcnt.stop`](#pcntstop)
* **[11. uart](#11-uart)**: [`uart.start`](#uartstart), [`uart.stop`](#uartstop), [`uart.write`](#uartwrite), [`uart.stats`](#uartstats)
* **[12. Events](#12-events)**
  * [`:gpio.change`](#gpiochange), [`:gpio.adc`](#gpioadc), [`:gpio.pwm_fade_end`](#gpiopwm_fade_end)
  * [`:pcnt.reach`](#pcntreach)
  * [`:uart.*`](#uart)
  * [`:ir`](#ir)
  * [`:espnow.recv`](#espnowrecv), [`:espnow.send`](#espnowsend-1), [`:espnow.stop`](#espnowstop-1)
  * [`:wifi.*`](#wifi), [`:ble.*`](#ble), [`:sleep.*`](#sleep), [`:debug.fps`](#debugfps-1)

---

## 1. `clock`

Part of the core (`env/esp32.atm`), included by every module.

### `clock.now`
* **Syntax:** `clock.now` (a field)
* **Value:** `number`, the time since boot, in the unit of the build. It
  is updated at each step of the environment, and after a light sleep.

```atmos
val start = clock.now
await 100ms
print("elapsed:", clock.now - start)
```

---

## 2. `gpio`

`include "../env/gpio.atm"`: digital I/O, pin changes, ADC reads, and
PWM (LEDC) with hardware fades.

### `gpio.setup`
Configures a pin. If the pin was attached to a PWM channel, it is
detached first. `gpio.mode` is the same function.
* **Syntax:** `gpio.setup(pin, mode)`
* **Arguments:**
  * `pin`: `integer`.
  * `mode`: `"input"`, `"input_pullup"`, `"input_pulldown"`, `"output"` or `"open_drain"`.

```atmos
gpio.setup(22, "output")
gpio.setup(34, "input")
```

### `gpio.read`
* **Syntax:** `gpio.read(pin)`
* **Returns:** `integer`: `0` (LOW) or `1` (HIGH).

### `gpio.write`
* **Syntax:** `gpio.write(pin, value)`
* **Arguments:**
  * `value`: `boolean`, or a `number` (`0` is LOW, any other is HIGH).

### `gpio.watch`
Enables the interrupt of a pin: each change is emitted as
**[`:gpio.change`](#gpiochange)**.
* **Syntax:** `gpio.watch(pin [, edge])`
* **Arguments:**
  * `edge`: `"rising"`, `"falling"`, `"both"`, or `"change"` (the default).

```atmos
gpio.setup(4, "input_pullup")
gpio.watch(4, "falling")
loop {
    val e = await :gpio.change [pin=4, edge="falling"]
    print("pressed at", e.time)
}
```

### `gpio.unwatch`
Disables the interrupt of a pin.
* **Syntax:** `gpio.unwatch(pin)`

### `gpio.read_adc`
Reads the raw analog value of a pin.
* **Syntax:** `gpio.read_adc(pin [, attenuation])`
* **Arguments:**
  * `attenuation`: the input range:
    * `"0db"` or `0`: 0 V to 1.1 V;
    * `"2.5db"` or `2`: 0 V to 1.25 V;
    * `"6db"` or `6`: 0 V to 1.75 V;
    * `"12db"`/`"11db"` or `12`/`11`: 0 V to 3.3 V (the default).
* **Returns:** `integer`, `0` to `4095`.
* > [!WARNING]
  > ADC2 shares circuitry with the 2.4 GHz radio: while `wifi`, `espnow` or
  > `ble` is active, a read of an ADC2 pin (GPIO 0, 2, 4, 12–15, 25–27) fails
  > or gives noise. Stick to ADC1 pins (GPIO 32–39).

```atmos
val raw = gpio.read_adc(34)
print("volts:", (raw / 4095) * 3.3)
```

### `gpio.watch_adc`
Adds or updates one or more ADC pins (direct pins and/or pins behind an
external analog multiplexer such as a 74HC4051 or CD74HC4067) in the
background periodic ADC scanner. After each completed scan, emits
**[`:gpio.adc`](#gpioadc)** with readings mapped by pin (and by mux channel
for muxed pins).

On dual-core ESP32 boards, scanning runs in a dedicated Core 1 task using
staggered one-shot `esp_timer` wakes (zero busy-waiting, and mux select pins
switch immediately after each read so the next channel settles while sleeping).
* **Syntax:** `gpio.watch_adc(spec [, options])`
* **Arguments:**
  * `spec`:
    * a single ADC pin `integer` (e.g. `34`; may also take `mux` and
      `channels` in `options`),
    * a single mux entry table `[pin=..., mux=[S0, S1, ...], channels=[...], atten=...]`, or
    * an array mixing pin integers and mux entry tables (up to `16` total
      samples per scan).
    * `mux`: array of `1`–`4` output GPIO pins (LSB first: `[S0, S1, S2]` for
      an 8-channel mux); automatically configured as `"output"`.
    * `channels`: optional array of mux channel numbers to scan (defaults to
      `0 .. 2^#mux - 1`).
  * `options`: optional table with:
    * `period`: scan period in clock units (e.g. `1ms`, `500us`, `20ms`;
      minimum `100us`, default `10ms` when starting fresh, or keeps the
      current period when adding more pins).
    * `atten`: default attenuation (`"0db"`, `"2.5db"`, `"6db"`, `"11db"`,
      `"12db"` or `0, 2, 6, 11, 12`; default `"12db"`).
* > [!WARNING]
  > Always use **ADC1 pins (GPIO 32–39)** for `gpio.watch_adc` when `wifi`,
  > `espnow` or `ble` is active: ADC2 pins (GPIO 0, 2, 4, 12–15, 25–27)
  > conflict with the radio and will fail or return noisy samples under
  > continuous background scanning.

```atmos
;; 8-channel 74HC4051 mux on GPIO 36 + 2 direct side sensors at 1 kHz:
gpio.watch_adc([
    [pin=36, mux=[17, 16, 4], channels=[0, 1, 2, 3, 4, 5, 6, 7]],
    34,
    35,
], [period=1ms])

val e = await :gpio.adc
val line0 = e.values@36@0     ;; mux channel 0 on GPIO 36
val left  = e.values@34       ;; direct GPIO 34
val right = e.values@35       ;; direct GPIO 35
```

### `gpio.unwatch_adc`
Stops watching `pin` in the background ADC scanner (remaining watched pins
keep their keys in `e.values`, and the scanner stops when no pins remain).
Calling `gpio.unwatch_adc()` with no argument stops all watched ADC pins.
Also called automatically when the program ends.
* **Syntax:** `gpio.unwatch_adc([pin])`

### `gpio.setup_pwm`
Configures a PWM channel and its timer.
* **Syntax:** `gpio.setup_pwm(channel, frequency, resolution)`
* **Arguments:**
  * `channel`: `integer`, `0` to `7`; the timer is `channel % 4`.
  * `frequency`: `integer`, in Hz.
  * `resolution`: `integer`, the bits of the duty, `1` to `20`.

### `gpio.attach_pwm`
Attaches an output pin to a configured channel. Many pins may share a
channel; a pin attached to another channel is detached from it first.
* **Syntax:** `gpio.attach_pwm(pin, channel)`

### `gpio.detach_pwm`
Detaches a pin from its channel, and resets the pin. The channel, and
the other pins on it, go on.
* **Syntax:** `gpio.detach_pwm(pin)`

### `gpio.stop_pwm`
Stops the output of a channel, holding it at level 0.
* **Syntax:** `gpio.stop_pwm(channel)`

### `gpio.write_pwm`
Sets the duty of a channel.
* **Syntax:** `gpio.write_pwm(channel, duty)`
* **Arguments:**
  * `duty`: `integer`, `0` to 2<sup>resolution</sup> − 1 (out of range is an error).

### `gpio.fade_pwm`
Starts a hardware fade of the duty; when it ends,
**[`:gpio.pwm_fade_end`](#gpiopwm_fade_end)** is emitted.
* **Syntax:** `gpio.fade_pwm(channel, duty, duration_ms)`
* **Arguments:**
  * `duty`: `integer`, the target, as in `write_pwm`.
  * `duration_ms`: `integer`, in milliseconds in every build.

```atmos
gpio.setup_pwm(0, 5000, 13)
gpio.attach_pwm(19, 0)
loop {
    gpio.fade_pwm(0, 8191, 1000)
    await :gpio.pwm_fade_end [channel=0]
    gpio.fade_pwm(0, 0, 500)
    await :gpio.pwm_fade_end [channel=0]
}
```

---

## 3. `ir`

`include "../env/ir.atm"`: one IR receiver over the RMT, which decodes
NEC (standard and extended), Samsung, Sony SIRC and LG frames, and emits
each as **[`:ir`](#ir)**. It reports frames only: the meaning of a
command belongs to the program.

### `ir.start`
* **Syntax:** `ir.start(pin [, options])`
* **Arguments:**
  * `pin`: the output of a demodulating receiver (active low, such as TSOP4838 or VS1838B).
  * `options.glitch_ns`: shorter pulses are filtered out (default `1250`, at most `3187`, `0` disables the filter).
  * `options.idle_ns`: a level this long ends a frame (default `15000000`, 15 ms).

### `ir.stop`
Stops the receiver and releases its RMT channel, task and queues.
* **Syntax:** `ir.stop()`

### `ir.stats`
* **Syntax:** `ir.stats()`
* **Returns:** `[captured, decoded, invalid, dropped]`: `invalid` counts
  waveforms that are no supported frame; `dropped`, frames lost because
  the queue (of 16) was full.

Decoding, compared with Arduino-IRremote (`IrReceiver.decodedIRData`):

* **NEC**: 8-bit and extended 16-bit addresses, 8-bit commands, repeat frames.
* **Samsung**: 32-bit frames and repeat codes. A 16-bit command is reduced
  to its first 8 bits; a duplicated 8-bit address is given as the whole
  16-bit value (IRremote gives one byte); the inverse-byte parity is not
  checked; the short SamsungLG repeat is not decoded yet.
* **Sony SIRC**: 12, 15 and 20 bits. The default `idle_ns` of 15 ms can
  merge Sony20 frames whose gap is shorter.
* **LG**: 28-bit frames with a 4-bit checksum, and repeat codes.
* A complete frame equal to one received less than 120 ms before is a
  repeat (IRremote uses gaps per protocol).
* Unknown protocols and malformed frames emit nothing; they count in
  `ir.stats().invalid`.

---

## 4. `espnow`

`include "../env/espnow.atm"`: connectionless messages between boards,
over the Wi-Fi radio, which it shares with [`wifi`](#5-wifi). Including
it links the Wi-Fi stack.

### `espnow.init`
Starts ESP-NOW: Wi-Fi in station mode, on channel 1, with power saving
off (so that no message is missed), and the broadcast peer added. Starts
the radio again if it is off (after `espnow.stop`, or a sleep). Does
nothing if ESP-NOW is running.
* **Syntax:** `espnow.init()`

### `espnow.stop`
Stops ESP-NOW; the radio turns off only if `wifi` does not use it.
* **Syntax:** `espnow.stop()`
* **Behavior:**
  * Emits **[`:espnow.stop [reason="stopped"]`](#espnowstop-1)** if ESP-NOW was running; does nothing otherwise.
  * Forgets every peer: add them again after the next `espnow.init`.
  * Messages that arrived before the stop are delivered before `:espnow.stop`; none after it. Messages sent to the board while it is stopped are lost, and the result of a send in flight is dropped.
  * `sleep.deep` and `sleep.light` call it (`reason="sleep"`), and so does the end of the program (`reason="quit"`).

### `espnow.add_peer`
Registers a peer, before unicast messages to it.
* **Syntax:** `espnow.add_peer(mac)`
* **Arguments:**
  * `mac`: `string`, as `"24:0a:c4:05:06:07"`.

### `espnow.send`
Sends a message, without waiting: the result comes as
**[`:espnow.send`](#espnowsend-1)**.
* **Syntax:** `espnow.send(mac, data)`
* **Arguments:**
  * `mac`: `string`, a peer, or `"ff:ff:ff:ff:ff:ff"` for a broadcast.
  * `data`: `string`, up to 250 bytes.

```atmos
espnow.send(peer, "hello")
val r = await :espnow.send [mac=peer]
if r.status == "success" {
    print("delivered")
}
```

### `espnow.get_mac`
* **Syntax:** `espnow.get_mac()`
* **Returns:** `string`, the MAC of the board, as `"24:0a:c4:05:06:07"`.

### `espnow.get_channel`
* **Syntax:** `espnow.get_channel()`
* **Returns:** `integer`, the channel of the radio, `1` to `14`.

### `espnow.set_channel`
* **Syntax:** `espnow.set_channel(channel)`
* **Arguments:**
  * `channel`: `integer`, `1` to `14`. While `wifi` is connected to an AP,
    the AP dictates the channel.

---

## 5. `wifi`

`include "../env/wifi.atm"`: non-blocking Wi-Fi station (STA), SoftAP,
and asynchronous scans. It shares the radio with [`espnow`](#4-espnow)
(see [env.md](env.md)).

### `wifi.connect`
Starts Wi-Fi in STA mode (or `APSTA` if SoftAP is active) and starts a
connection to an access point.
* **Syntax:** `wifi.connect(ssid [, password [, options]])`
* **Arguments:**
  * `ssid`: `string`, 1 to 32 characters.
  * `password`: `string` or `nil` (up to 64 characters; `nil` or `""` for an open network).
  * `options`: a table with any of:
    * `bssid`: `string` (`"aa:bb:cc:dd:ee:ff"`), to connect to that AP only.
    * `channel`: `integer`, `1` to `14`.
    * `hostname`: `string`, for DHCP.
    * `power_save`: `"none"`, `"min"` or `"max"`.
* **Events:** **[`:wifi.connected`](#wifi)** and **[`:wifi.got_ip`](#wifi)** on success, **[`:wifi.disconnected`](#wifi)** on a failure or a drop.

### `wifi.disconnect`
Disconnects from the AP, keeping Wi-Fi started. Emits `:wifi.disconnected`.
* **Syntax:** `wifi.disconnect()`

### `wifi.stop`
Stops STA, SoftAP and any scan in progress. The radio turns off only if
`espnow` does not use it: `wifi.stop` does not end ESP-NOW.
* **Syntax:** `wifi.stop()`
* **Events:** tells the program of everything it ends, once (what
  ESP-IDF posts afterwards for the same is dropped):
  * **[`:wifi.scan [status="stopped"]`](#wifi)** for a scan in progress;
  * **[`:wifi.ap.disconnected [reason=8]`](#wifi)** for each SoftAP client;
  * **[`:wifi.disconnected [reason=8]`](#wifi)** if STA was connecting or connected.
* `sleep.deep`, `sleep.light` and the end of the program call it.

### `wifi.scan`
Starts a scan of the access points nearby, starting Wi-Fi in STA (or
APSTA) mode if needed. A scan in progress is an error.
* **Syntax:** `wifi.scan([options])`
* **Arguments:**
  * `options`: a table with any of:
    * `ssid`: `string`, to scan for that SSID only.
    * `channel`: `integer`, `1` to `14` (`0` or none: all channels).
    * `hidden`: `boolean`, to also list hidden networks (default `false`).
    * `max_aps`: `integer`, the most APs given (default `20`, at most `32`, strongest first).
* **Events:** **[`:wifi.scan`](#wifi)** when the scan ends: check its
  `status` before reading `aps`, which is `nil` unless `"success"`.

```atmos
wifi.scan([max_aps=10])
val s = await :wifi.scan
if s.status == "success" {
    loop _, ap in s.aps {
        print(ap.ssid, ap.rssi, ap.channel, ap.auth)
    }
}
```

### `wifi.start_ap`
Starts a SoftAP (gateway `192.168.4.1`). If STA or ESP-NOW is active, the
radio goes to `APSTA` mode, and both go on.
* **Syntax:** `wifi.start_ap(ssid [, password [, options]])`
* **Arguments:**
  * `ssid`: `string`, 1 to 32 characters.
  * `password`: `string` or `nil` (8 to 64 characters for WPA2-PSK; `nil` or `""` for an open AP).
  * `options`: a table with any of:
    * `channel`: `integer`, `1` to `13` (default `1`).
    * `max_conn`: `integer`, `1` to `10` (default `4`).
    * `hidden`: `boolean` (default `false`).
* **Events:** **[`:wifi.ap.connected`](#wifi)**, **[`:wifi.ap.sta_ip`](#wifi)** and **[`:wifi.ap.disconnected`](#wifi)**, as clients come and go.

### `wifi.stop_ap`
Stops the SoftAP. If STA or ESP-NOW is active, the radio goes back to STA
mode without interrupting them; otherwise it stops.
* **Syntax:** `wifi.stop_ap()`
* **Events:** **[`:wifi.ap.disconnected [reason=8]`](#wifi)** for each client still connected.

### `wifi.status`
* **Syntax:** `wifi.status()`
* **Returns:** the state of STA: `"stopped"`, `"disconnected"`, `"connecting"`, `"connected"` or `"got_ip"`.

### `wifi.info`
* **Syntax:** `wifi.info()`
* **Returns:** a table with:
  * `state`: as `wifi.status()`;
  * `ap_active`: `boolean`;
  * `mac`, `ap_mac`: the MACs of STA and SoftAP;
  * `ssid`, `bssid`, `rssi`: while STA is connected (`nil` otherwise);
  * `channel`: while STA or SoftAP is active (`nil` when stopped);
  * `ip`, `netmask`, `gateway`: while STA has an IPv4 address (`nil` otherwise);
  * `ap_ssid`, `ap_ip`: while SoftAP is active (`nil` otherwise).

### `wifi.get_mac`
* **Syntax:** `wifi.get_mac()`
* **Returns:** `string`, the MAC of STA.

### `wifi.get_channel`
* **Syntax:** `wifi.get_channel()`
* **Returns:** `integer`, the channel of the radio (shared with ESP-NOW),
  `1` to `14`. An error if Wi-Fi was never started.

---

## 6. `preferences`

`include "../env/preferences.atm"`: integers, booleans and strings kept
in the flash (NVS), under a namespace. One namespace is open at a time,
used through the module. Namespaces and keys have 1 to 15 characters.

### `preferences.open`
Opens a namespace. `preferences.begin` is the same function.
* **Syntax:** `preferences.open(namespace [, readonly [, partition]])`
* **Arguments:**
  * `readonly`: `boolean` (default `false`).
  * `partition`: `string` (default `"nvs"`).

### `preferences.close`
Commits what is pending and closes the namespace. The end of the program
calls it.
* **Syntax:** `preferences.close()`

### `preferences.commit`
Commits the writes made with `commit=false`.
* **Syntax:** `preferences.commit()`

### `preferences.put_*` / `get_*`
* **Syntax:**
  * `preferences.put_int(key, value [, commit])` / `preferences.get_int(key [, default])`: a 32-bit signed integer;
  * `preferences.put_bool(key, value [, commit])` / `preferences.get_bool(key [, default])`;
  * `preferences.put_string(key, value [, commit])` / `preferences.get_string(key [, default])`.
* **Arguments:**
  * `commit`: `boolean`, `false` to batch writes until `preferences.commit()` (default `true`: commits at once).
  * `default`: the result when the key is absent (default `nil`).
* **Returns:** a `get_*` gives the value, or `default`.

### `preferences.is_key`
* **Syntax:** `preferences.is_key(key)`
* **Returns:** `boolean`.

### `preferences.remove`
* **Syntax:** `preferences.remove(key [, commit])`

### `preferences.clear`
Removes every key of the namespace.
* **Syntax:** `preferences.clear([commit])`

```atmos
preferences.open("app")
preferences.put_int("start", 100, false)
preferences.put_int("stop", 200, false)
preferences.commit()
print(preferences.get_int("start"), preferences.get_int("other", 0))
preferences.close()
```

---

## 7. `sleep`

`include "../env/sleep.atm"`: deep sleep, light sleep, the causes of a
wake and of a reset, and a key-value store in RTC memory.

### `sleep.deep`
Enters deep sleep (CPU and main SRAM off; waking reboots the board).
Validates the arguments, emits `:sleep.before` globally, configures the
wakeup sources and the isolation of RTC pins, and powers down at once.
Never returns on the board.
* **Note:** it powers down without draining the peripherals: recent
  serial output (`print`, also inside `:sleep.before`) and I/O in flight
  (Wi-Fi/ESP-NOW, PWM, RMT) may be cut off. Keep `:sleep.before` to state
  or shutdown work (e.g. `sleep.rtc_put_*`).
* **Radios:** right after `:sleep.before` (in which they still work),
  stops every radio that the program includes (`wifi.stop`,
  `espnow.stop`), as ESP-IDF requires. Their events are lost with the
  reboot.
* **Syntax:** `sleep.deep(duration)` or `sleep.deep(options)`
* **Arguments:**
  * `duration`: a positive clock duration (e.g. `30s`), the same as `[duration=...]`.
  * `options`: a table of wakeup sources (the first that fires wakes the board):
    * `duration`: a positive clock duration, for the RTC timer.
    * `ext0`: `[pin=int, level=0|1, pull="none"|"up"|"down"]`, one RTC GPIO (`0, 2, 4, 12–15, 25–27, 32–39` on the ESP32).
    * `ext1`: `[pins=[int, ...], mode="any_high"|"all_low"]`, many RTC GPIOs (`any_high`: any is high; `all_low`: all are low).
    * `isolate`: `[int, ...]`, RTC GPIOs isolated before sleeping, to reduce leakage.
    * `force`: `boolean` (default `false`), `true` to allow a deep sleep with no wakeup source.

### `sleep.light`
Enters light sleep (CPU paused; SRAM and the Atmos tasks stay and resume
on wake). Emits `:sleep.before`, sleeps until the first wakeup source
fires, updates `clock.now`, emits `:sleep.wake`, and returns.
* **Note:** it gates the peripherals at once, without draining them:
  recent serial output and peripheral activity in flight may be cut off.
* **Radios:** as `sleep.deep`, it stops the radios right after
  `:sleep.before`. After waking, their `:wifi.disconnected`,
  `:wifi.ap.disconnected`, `:wifi.scan [status="stopped"]` and
  `:espnow.stop [reason="sleep"]` come after `:sleep.wake`; the program
  starts the radios again (`wifi.connect`, `espnow.init`).
* **Syntax:** `sleep.light(duration)` or `sleep.light(options)`
* **Arguments:**
  * `duration`, or `options` with `duration`, `ext0`, `ext1`, and/or
    `gpio` (`[pin=int, level=0|1]`, or a list of them; any digital GPIO).
* **Returns:** `[cause=string, causes=[string, ...], pins=[int, ...], slept=number]`.

### `sleep.cause` / `sleep.causes`
The cause(s) of the last wake from a deep or light sleep.
* **Syntax:** `sleep.cause()`: `"none"`, `"timer"`, `"ext0"`, `"ext1"`, `"gpio"`, `"touch"`, `"ulp"`, `"uart"`, `"wifi"`, `"bt"` or `"other"`.
* **Syntax:** `sleep.causes()`: a vector of every active cause.

### `sleep.wakeup_pins`
* **Syntax:** `sleep.wakeup_pins()`
* **Returns:** a vector of the GPIOs that caused an `ext1` wake (`[]` otherwise).

### `sleep.reset_reason`
* **Syntax:** `sleep.reset_reason()`
* **Returns:** the reason of the reset at boot: `"poweron"`, `"ext"`,
  `"sw"`, `"panic"`, `"int_wdt"`, `"task_wdt"`, `"wdt"`, `"deepsleep"`,
  `"brownout"`, `"sdio"`, `"usb"`, `"jtag"`, `"efuse"`, `"pwr_glitch"`,
  `"cpu_lockup"` or `"unknown"`.

### `sleep.rtc_*`
A key-value store in RTC slow memory, with a checksum: up to 32 keys (1
to 15 characters), strings up to 63 bytes. It survives deep sleep with no
wear of the flash, and is cleared on a cold boot or power loss.
* `sleep.rtc_put_int(key, value)` / `sleep.rtc_get_int(key [, default])`
* `sleep.rtc_put_bool(key, value)` / `sleep.rtc_get_bool(key [, default])`
* `sleep.rtc_put_string(key, value)` / `sleep.rtc_get_string(key [, default])`
* `sleep.rtc_is_key(key)` (`boolean`) / `sleep.rtc_remove(key)` / `sleep.rtc_clear()`

A `get_*` of an absent key gives its `default` (or `nil`).

---

## 8. `ble`

`include "../env/ble.atm"`: BLE (NimBLE), with the board as a peripheral
(a GATT server that a phone or another device connects to), advertising,
scanning, and the board as a central (it connects to a peripheral, and
reads, writes and subscribes to its characteristics: a GATT client). Up
to 3 connections at once, of both roles. Including it links the BLE
stack; a program that does not include it gets the memory of the
Bluetooth controller back at boot.

BLE has its own controller: `ble.stop` does not touch Wi-Fi or ESP-NOW,
nor do they touch BLE, but they share the antenna, and ESP-NOW loses
more messages while BLE is busy. The board is a Bluetooth 4.2 device: an
advertisement holds 31 bytes, and a scan response 31 more.

UUIDs are strings: 16-bit (`"180f"`), 32-bit (`"0000180f"`), or 128-bit
(`"6e400001-b5a3-f393-e0a9-e50e24dcca9e"`). A characteristic is named by
its UUID, as it was declared. Values are strings (bytes), up to 244.

### `ble.start`
Starts BLE, with a GATT server declared once: to change it, `ble.stop`
and start again.
* **Syntax:** `ble.start([config])`
* **Arguments:**
  * `config.name`: `string`, the name of the device, up to 29 characters (default `"atmos"`).
  * `config.services`: a vector of services, at most 4, each `[uuid, chars]`:
    * `chars`: a vector of characteristics, at most 16 in all, each
      `[uuid, read, write, notify, indicate, value]`: the properties
      are booleans (default `false`; `write` accepts both write with and
      without response), `value` the initial value (default `""`).

```atmos
ble.start([
    name = "atmos-led",
    services = [
        [uuid=SVC, chars=[
            [uuid=LED, write=true],
            [uuid=BTN, read=true, notify=true, value="0"],
        ]],
    ],
])
```

### `ble.stop`
Ends BLE: each connection ends (**[`:ble.disconnected [reason=0x16]`](#ble)**),
and a scan in progress (**[`:ble.scan [status="stopped"]`](#ble)**), once
each. The server is forgotten. `sleep.deep`, `sleep.light` and the end of
the program call it.
* **Syntax:** `ble.stop()`

### `ble.advertise`
Advertises until a central connects (the advertising then stops: the
program advertises again when it wants more connections, up to 3), or
until `ble.stop_advertise`. Called again, it advertises with the new
options. The name goes in the advertisement if it fits, else in the scan
response.
* **Syntax:** `ble.advertise([options])`
* **Arguments:**
  * `options.name`: `string` (default: the name of `ble.start`).
  * `options.uuids`: a vector of UUIDs of services, at most 4.
  * `options.data`: `string`, the manufacturer data.
  * `options.interval`: a clock duration, 20 ms to 10.24 s (default: the stack's).
  * `options.connectable`: `boolean` (default `true`).
* The UUIDs and the data must fit in 31 bytes with the flags (3 bytes):
  a 128-bit UUID takes 18.

### `ble.stop_advertise`
* **Syntax:** `ble.stop_advertise()`

### `ble.set` / `ble.get`
The value of a characteristic lives in the driver: a read of a client
gets the last `ble.set` (or write of a client), at once, with no event.
* **Syntax:** `ble.set(uuid, value)`: also notifies (or indicates) the
  clients that subscribed (a notification carries the first MTU−3 bytes).
  Returns `true` if queued cleanly, or `false` if the local BLE TX buffer
  was temporarily full so the program can retry.
* **Syntax:** `ble.get(uuid)`: the value, `string`.

### `ble.disconnect`
Ends a connection: **[`:ble.disconnected [reason=0x16]`](#ble)** follows.
* **Syntax:** `ble.disconnect(conn)`

### `ble.get_mac`
* **Syntax:** `ble.get_mac()`
* **Returns:** `string`, the Bluetooth address of the board.

### `ble.scan`
Scans for advertisements: each one heard is a **[`:ble.adv`](#ble)**,
and the end is **[`:ble.scan`](#ble)**. One scan at a time.
* **Syntax:** `ble.scan([options])`
* **Arguments:**
  * `options.duration`: a clock duration (default: until `ble.stop_scan`).
  * `options.active`: `boolean`, asks for the scan responses, which come as
    advertisements of their own (default `true`).
  * `options.duplicates`: `boolean`, every advertisement, not each device once (default `false`).

```atmos
ble.scan([duration=10s])
watching :ble.scan {
    loop {
        val a = await :ble.adv
        print(a.addr, a.rssi, a.name)
    }
}
```

### `ble.stop_scan`
Ends the scan: **[`:ble.scan [status="stopped"]`](#ble)**.
* **Syntax:** `ble.stop_scan()`

### `ble.connect`
Connects to a peripheral, as a central, and discovers its services: then
**[`:ble.connected [role="central"]`](#ble)**. If it fails (no answer in
`timeout`, or the discovery failed),
**[`:ble.disconnected [conn=nil, reason=0x3e]`](#ble)**. A scan in
progress stops first (**[`:ble.scan [status="stopped"]`](#ble)**). One
attempt at a time.
* **Syntax:** `ble.connect(addr [, options])`
* **Arguments:**
  * `addr`: `string`, as the `addr` of **[`:ble.adv`](#ble)**.
  * `options.timeout`: a clock duration (default `5s`).
  * `options.random`: `boolean`, a random address (default: as heard in a
    scan, else public).

```atmos
ble.scan()
val a = await :ble.adv [name="atmos-led"]
ble.connect(a.addr)
val e = await <:ble.connected [addr=a.addr] || :ble.disconnected [addr=a.addr]>
if e ?? :ble.disconnected {
    print("failed to connect, reason", e.reason)
}
```

Await both outcomes: an `await :ble.connected` alone waits forever if
the connection fails.

### `ble.services`
What `ble.connect` discovered on the peer, in the shape of the
`services` of `ble.start` (at most 8 services and 24 characteristics).
* **Syntax:** `ble.services(conn)`
* **Returns:** `[[uuid, chars=[[uuid, read, write, notify, indicate], ...]], ...]`.

### `ble.read`
Reads a characteristic of the peer: **[`:ble.client.read`](#ble)**
gives the value (at most MTU−1 bytes).
* **Syntax:** `ble.read(conn, uuid)`

### `ble.write`
Writes a characteristic of the peer: **[`:ble.client.write`](#ble)**
gives the result.
* **Syntax:** `ble.write(conn, uuid, data [, response])`
* **Arguments:**
  * `response`: `boolean` (default `true`): the peer confirms the write;
    `false` sends it at once, with no confirmation ("write without
    response", if the characteristic allows it), and the result only says
    that it was sent.

### `ble.subscribe` / `ble.unsubscribe`
Turns the notifications (or indications) of a characteristic of the
peer on or off: **[`:ble.client.subscribe`](#ble)** gives the result,
then each notification is a **[`:ble.client.notify`](#ble)**.
* **Syntax:** `ble.subscribe(conn, uuid)`, `ble.unsubscribe(conn, uuid)`

The requests on a connection run one at a time, in the order they were
made (BLE allows one in course): a program may make several, and await
their results in order; at most 4 wait. A characteristic that the peer
does not have, or that does not allow the request (as a read of one that
is not readable), raises an error at once. The UUID of a result is the
peer's, in lowercase. When the connection ends, the requests waiting
give no result: watch `:ble.disconnected`.

### `ble.stats`
* **Syntax:** `ble.stats()`
* **Returns:** `[dropped]`: the events lost because the queue (of 16) was
  full, as with many advertisements and `duplicates=true`.

---

## 9. `debug`

`include "../env/debug.atm"`: memory and steps per second, to compare
builds on the board.

### `debug.meminfo`
* **Syntax:** `debug.meminfo()`
* **Returns:** a table, in bytes:
  * `heap_total`, `heap_free`, `heap_min_free`, `heap_largest_free`;
  * `internal_total`, `internal_free`, `internal_min_free`, `internal_largest_free`;
  * `stack_total`, `stack_used` (now), `stack_peak`, `stack_free` (the least free ever): the stack of the program;
  * `static_ram` (`.data` + `.bss`);
  * `flash_app` (the image), `flash_partition`, `flash_chip`.

### `debug.Mem`
* **Syntax:** `debug.Mem([period])`: `period` is a duration or an event,
  as `loop on` takes (default `1s`).

A task that prints, at each `period`, the RAM, the heap, the stack and
the flash, used of total, with peaks, in KB:

```
[MEM] RAM 58.0/338.0 KB (17.2%, static 18.0) | Heap 40.0/320.0 KB, peak 50.0 | Stack 2.0/16.0 KB, peak 12.0 | Flash 357.0/4032.0 KB (8.9%), chip 4096 KB
```

### `debug.Fps`
* **Syntax:** `debug.Fps([period])`: `period` is a duration or an event,
  as `watching` takes (default `1s`).

A task that prints, at each `period`, the steps of the clock in that
period (`FPS: n`). With the build option `ESP32_FPS`, the clock never
blocks and each step emits **[`:debug.fps`](#debugfps-1)**, which it
counts; otherwise it counts the steps that move the time, which are few
when nothing happens.

```atmos
include "../env/debug.atm"
spawn debug.Mem(5s)         ;; every 5 seconds
spawn debug.Fps()           ;; every second
spawn debug.Mem(:button)    ;; at each :button
```

---

## 10. `pcnt`

`include "../env/pcnt.atm"`: hardware Pulse Counter (PCNT) units `0` to `7`,
for quadrature encoders and high-rate pulse counting with zero CPU interrupts
per edge. Each unit maintains an overflow-free signed 32-bit count and supports
a hardware watchpoint that emits **[`:pcnt.reach`](#pcntreach)**.

> [!NOTE]
> A pin owned by `pcnt` should not also be watched with `gpio.watch`. Input-only
> GPIOs (`34`–`39`) work with `pcnt`, but have no internal pull resistors
> (`pull="up"`/`"down"` raises an error on them).

### `pcnt.setup`
Configures and starts a hardware PCNT unit. Calling it on a unit that is already
active replaces its configuration.
* **Syntax:** `pcnt.setup(unit, pin_a [, options])`
* **Arguments:**
  * `unit`: `integer`, `0` to `7`.
  * `pin_a`: `integer`, GPIO pin for channel A (or the pulse input).
  * `options`: an optional table with any of:
    * `pin_b`: `integer`, GPIO pin for quadrature channel B (`nil` for single-pin pulse counting).
    * `mode`: `string`:
      * with `pin_b`: `"x1"`, `"x2"` (default: counts both edges of `pin_a`), or `"x4"` (counts all edges of both pins);
      * without `pin_b`: `"rising"` (default), `"falling"`, or `"both"`.
    * `pull`: `"none"` (default), `"up"`, or `"down"`.
    * `invert`: `boolean` (default `false`), negates the counting direction.
    * `glitch_ns`: `integer`, `0` to `12787` (default `1000`, `0` disables the hardware glitch filter).

```atmos
include "../env/pcnt.atm"

pcnt.setup(0, 21, [pin_b=22, mode="x2", pull="up", invert=true])
pcnt.setup(1, 18, [pin_b=19, mode="x2", pull="up"])
print(pcnt.read(0), pcnt.read(1))
```

### `pcnt.read`
* **Syntax:** `pcnt.read(unit)`
* **Returns:** `integer`, the current signed 32-bit pulse count.

### `pcnt.clear`
Resets the count of a unit to `0`.
* **Syntax:** `pcnt.clear(unit)`

### `pcnt.watch`
Sets a hardware watchpoint on `unit` (replacing any previous watchpoint on that
unit): when the signed 32-bit count reaches `target` from either direction,
**[`:pcnt.reach`](#pcntreach)** is emitted.
* **Syntax:** `pcnt.watch(unit, target)`
* **Arguments:**
  * `target`: `integer`, any signed 32-bit count.

```atmos
pcnt.watch(0, pcnt.read(0) + 1000)
val e = await :pcnt.reach [unit=0]
print("reached", e.count, "at", e.time)
```

### `pcnt.unwatch`
Disables the watchpoint on `unit`.
* **Syntax:** `pcnt.unwatch(unit)`

### `pcnt.stop`
Stops and releases a PCNT unit (idempotent). The end of the program stops all
active units.
* **Syntax:** `pcnt.stop(unit)`

---

## 11. `uart`

`include "../env/uart.atm"`: hardware UART ports `0`, `1` and `2`, with
event-driven RX and non-blocking buffered TX (zero busy waiting). Port `0` is
the USB-serial console and coexists with built-in `print(...)`.

### `uart.start`
Configures and starts a UART port and its background RX/TX workers. Raises if
`port` is already started.
* **Syntax:** `uart.start(port [, options])`
* **Arguments:**
  * `port`: `integer`, `0`, `1`, or `2`.
  * `options`: an optional table with any of:
    * `baud`: `integer`, `300` to `5000000` (default `115200`).
    * `tx`, `rx`: `integer` GPIO pins. On port `0`, omitting them keeps the board's USB-serial pins; on ports `1` and `2`, at least one of `tx` or `rx` is required (`tx` must be an output-capable GPIO `0`–`33`).
    * `lines`: `boolean` (default `false`): `true` assembles `\r`/`\n`-terminated lines (stripping line endings and ignoring empty lines), `false` emits raw chunks as they arrive (up to 256 bytes each).
    * `data_bits`: `5`, `6`, `7` or `8` (default `8`).
    * `parity`: `"none"` (default), `"even"` or `"odd"`.
    * `stop_bits`: `1` (default) or `2`.

### `uart.stop`
Stops a UART port, releases its driver and tasks, and emits
**[`:uart.stop [port, reason="stopped"]`](#uart)** (idempotent). The end of the
program stops all active ports (`reason="quit"`).
* **Syntax:** `uart.stop(port)`

### `uart.write`
Queues `data` (`string`, binary-safe) into the UART TX ring buffer without
blocking. Once pending bytes finish shifting out of the hardware FIFO,
**[`:uart.send [port, bytes, time]`](#uart)** is emitted (bursts written while
TX is busy are coalesced into one `:uart.send` carrying the total bytes sent).
* **Syntax:** `uart.write(port, data)`
* **Returns:** `integer`, bytes queued.

### `uart.stats`
* **Syntax:** `uart.stats(port)`
* **Returns:** `[rx_bytes, tx_bytes, dropped, overflows]`.

```atmos
include "../env/uart.atm"

uart.start(0, [lines=true])
watching :uart.stop [port=0] {
    loop {
        val e = await :uart.recv [port=0]
        uart.write(0, "echo: " ++ e.data ++ "\n")
    }
}
```

---

## 12. Events

### `:gpio.change`
A watched pin changed ([`gpio.watch`](#gpiowatch)).
* `:gpio.change [pin, value, edge, time]`: `value` is `0` or `1`; `edge` is `"rising"` or `"falling"`.

### `:gpio.adc`
A periodic background ADC scan completed ([`gpio.watch_adc`](#gpiowatch_adc)).
* `:gpio.adc [values, time]`: `values` is a table keyed by GPIO pin number —
  `values@pin` is the integer reading (`0`–`4095`) for a direct pin, or a
  table mapping mux channel number (`0`–`15`) to reading (`values@pin@ch`)
  for a muxed pin.

### `:gpio.pwm_fade_end`
A fade ended ([`gpio.fade_pwm`](#gpiofade_pwm)).
* `:gpio.pwm_fade_end [channel, time]`

All three are subtags of `:gpio`: `await :gpio` awakes on any of them.

### `:pcnt.reach`
A watched PCNT unit reached its target count ([`pcnt.watch`](#pcntwatch)).
* `:pcnt.reach [unit, count, time]`

Subtag of `:pcnt`.

### `:uart.*`
All are subtags of `:uart`:

* **`:uart.recv [port, data, time]`**: a chunk (`lines=false`) or trimmed line (`lines=true`) arrived on `port`.
* **`:uart.send [port, bytes, time]`**: `bytes` queued via `uart.write` finished shifting out of the hardware TX FIFO.
* **`:uart.stop [port, reason, time]`**: `port` stopped (`reason` is `"stopped"` or `"quit"`).

### `:ir`
A frame was decoded ([`ir.start`](#irstart)).
* `:ir [protocol, address, command, raw, bits, repeat, time]`:
  `protocol` is `"nec"`, `"samsung"`, `"sony"` or `"lg"`; `raw` is the
  frame as an integer (with 32-bit integers, above `0x7FFFFFFF` it wraps
  to a negative number); `bits` is its length (32 for NEC and Samsung, 12,
  15 or 20 for Sony, 28 for LG); `repeat` is `true` for a repeat.

```atmos
val k = await :ir [repeat=false]
match k.command {
    0x45 => print("power")
    0x46 => print("mode")
}
```

### `:espnow.recv`
A message arrived ([`espnow.init`](#espnowinit)).
* `:espnow.recv [mac, data, time]`

### `:espnow.send`
The result of a send ([`espnow.send`](#espnowsend)).
* `:espnow.send [mac, status, time]`: `status` is `"success"` or `"fail"`.
  For a unicast, `"success"` means that the peer acknowledged the
  message; for a broadcast, only that it was sent.

### `:espnow.stop`
ESP-NOW stopped ([`espnow.stop`](#espnowstop)).
* `:espnow.stop [reason, time]`: `reason` is `"stopped"` (`espnow.stop`),
  `"sleep"` or `"quit"` (the end of the program).

ESP-NOW has no connection, so this is its only sign of an end. A task
that waits for messages should watch it, or it waits forever after a
stop or a light sleep:

```atmos
watching :espnow.stop {
    loop {
        val r = await :espnow.recv
        print(r.mac, r.data)
    }
}
```

### `:wifi.*`
All are subtags of `:wifi`, and the SoftAP events of `:wifi.ap`:

* **`:wifi.connected [ssid, bssid, channel, time]`**: STA associated with an AP.
* **`:wifi.disconnected [ssid, bssid, reason, time]`**: STA disconnected, failed to connect, or `wifi.stop` (`reason=8`).
* **`:wifi.got_ip [ip, netmask, gateway, changed, time]`**: STA got an IPv4 address.
* **`:wifi.lost_ip [time]`**: STA lost its address.
* **`:wifi.scan [aps, status, time]`**: a scan ended. `status` is
  `"success"` (`aps` is the list, maybe empty), `"stopped"` (`wifi.stop`
  or a sleep ended it) or `"fail"` (ESP-IDF failed it); `aps` is `nil`
  unless `"success"`. Each AP is `[ssid, bssid, rssi, channel, auth]`,
  with `auth` one of `"open"`, `"wep"`, `"wpa"`, `"wpa2"`, `"wpa_wpa2"`,
  `"enterprise"`, `"wpa3"`, `"wpa2_wpa3"`, `"wapi"`, `"owe"` or `"unknown"`.
* **`:wifi.ap.connected [mac, aid, time]`**: a client joined the SoftAP.
* **`:wifi.ap.sta_ip [mac, ip, time]`**: the DHCP server gave a client an IP.
* **`:wifi.ap.disconnected [mac, aid, reason, time]`**: a client left, or
  `wifi.stop_ap`/`wifi.stop` disconnected it (`reason=8`).

```atmos
loop {
    wifi.connect("MySSID", "secret")
    watching :wifi.disconnected {
        val ip = await :wifi.got_ip
        print("online at", ip.ip)
        await(false)
    }
    await(5s)
}
```

### `:ble.*`
All are subtags of `:ble`:

* **`:ble.connected [conn, addr, role, time]`**: a connection began;
  `conn` names it, and `role` is the role of the board: `"peripheral"`
  (a central connected to it) or `"central"` (`ble.connect`).
* **`:ble.disconnected [conn, addr, role, reason, time]`**: it ended;
  `reason` is the HCI code (`0x13`: by the other side, `0x16`: by this
  board, as `ble.stop` and `ble.disconnect`, `0x08`: a timeout, `0x3e`:
  `ble.connect` failed, with `conn` `nil`).
* **`:ble.write [conn, uuid, data, time]`**: a client wrote a characteristic (the value is already set).
* **`:ble.subscribe [conn, uuid, notify, indicate, time]`**: a client turned notifications or indications on or off.
* **`:ble.mtu [conn, mtu, time]`**: the MTU of the connection was negotiated.
* **`:ble.adv [addr, rssi, name, uuids, data, connectable, time]`**: an
  advertisement was heard: `name` and `data` (the manufacturer data) are
  `nil` if absent, `uuids` a vector (maybe empty).
* **`:ble.scan [status, time]`**: a scan ended: `"done"` (its duration
  passed), `"stopped"` (`ble.stop_scan`, `ble.connect`, `ble.stop` or a
  sleep) or `"fail"`.
* **`:ble.client.read [conn, uuid, data, status, time]`**: the result of
  `ble.read`; `status` is `"success"` or `"fail"`.
* **`:ble.client.write [conn, uuid, status, time]`**: the result of `ble.write`.
* **`:ble.client.subscribe [conn, uuid, on, status, time]`**: the result
  of `ble.subscribe` (`on=true`) or `ble.unsubscribe`.
* **`:ble.client.notify [conn, uuid, data, indication, time]`**: a
  notification (or an indication) of the peer.

The `:ble.client` events are about the board as a central: `:ble.write`
is a client writing to the board, `:ble.client.write` the board writing
to a peer.

```atmos
loop {
    ble.advertise([uuids=[SVC]])
    val c = await :ble.connected
    watching :ble.disconnected [conn=c.conn] {
        loop {
            val w = await :ble.write [uuid=LED]
            gpio.write(2, w.data == "1")
        }
    }
}
```

### `:sleep.*`
* **`:sleep.before [mode, duration, time]`**: emitted globally (`emit
  @:global`) right before a deep or a light sleep, after the options are
  validated; `mode` is `"deep"` or `"light"`, `duration` a number or
  `nil`. It runs in the same reaction as the sleep: use it for state or
  shutdown, not for `print`. The radios still work here.
* **`:sleep.wake [cause, causes, pins, slept, time]`**: emitted globally
  right after `sleep.light` wakes.

```atmos
spawn {
    watching :sleep.before {
        defer { sleep.rtc_put_int("clean", 1) }
        await(false)
    }
}
;; wake after 30s, or when GPIO 0 (BOOT) goes low
sleep.deep([duration=30s, ext0=[pin=0, level=0, pull="up"]])
```

### `:debug.fps`
Each step of the clock, only with the build option `ESP32_FPS`
([`debug.Fps`](#debugfps)).
