# The ESP32 environment of ia-atmos/lang

The environment `env/` (its file `env/env.atm`, given to the compiler as
`--env=env/`) connects an Atmos program, compiled to C
by [ia-atmos/lang](https://github.com/ia-atmos/lang), to the ESP32. It
replaced the Lua implementation (removed; see the history in
`README.md`), with the same modules, functions and events, except for the
differences listed at the end. The reference of every
function and event of this version is [api.md](api.md).

A program imports the modules it uses, and only their drivers are
linked. A module is closed: it sees its own names and those of the
environment (`clock`, `esp32`), and gives its table to the `import`:

```
val gpio = import "../env/gpio.atm"
val ir   = import "../env/ir.atm"

ir.start(15)
val k = await :ir [repeat=false]
```

```
$ make -C ext/lang                          # the compiler
$ make test                                 # the tests, on the host
$ ext/lang/atmos --env=env/ app/init.atm    # a program, on the host
$ cd esp32 && idf.py build flash monitor    # the board (ESP-IDF v6)
```

## Layers

| Layer | Where | What |
|---|---|---|
| Program | `app/*.atm` | Atmos; imports the modules it uses |
| Environment | `env/env.atm`, `env/env.cfg` | the one environment of the board: the clock and the events of all drivers; `env.cfg` is the build of the host |
| Modules | `env/<module>.atm` | functions in Atmos, imported by the program; native literals call the drivers |
| Drivers | `drv/drv.h` | plain C, no Lua and no Atmos; a failure is a message |
| Board | `drv/esp32/*.c`, `esp32/` | ESP-IDF: GPIO, LEDC, ADC, PCNT, UART, RMT, ESP-NOW, Wi-Fi, BLE (NimBLE), Sleep/RTC, NVS |
| Host | `drv/host/host.c`, `Makefile` | a simulation with a virtual clock and scripted input |

There is one environment. Its `sleep` waits until the nearest timer of
the program, or until a driver queues an event, and gives the time that
passed, which the runtime emits; then its `step` emits the events that
the drivers queued, in the order
they happened, whatever driver queued them (each driver adds a source in
`drv/src.c`, and the oldest event of all goes first). On the board the wait arms a one-shot `esp_timer` (microsecond resolution,
ISR-dispatched, no busy waiting) and blocks on a semaphore that the timer
and driver interrupts give, so the CPU idles between events. A module with events (`gpio`, `pcnt`, `uart`, `ir`, `espnow`, `wifi`, `ble`) registers
in `esp32.drain` the function that emits the oldest event of its driver.

When the program ends, also with an error, the `finalize` of the
environment stops each module that holds a resource, in the reverse
order of import: `espnow.stop` (with `reason="quit"`), `wifi.stop` (the radio
turns off), `ble.stop`, `preferences.close` (which commits what is
pending), `pcnt.stop`, `uart.stop`, and `ir.stop`. Since `finalize` runs after the variables of the program are
released, these stops are kept in C (`esp_quit_add` in
`env/env.atm`), not in an Atmos table. `gpio` has no stop: it only
configures pins.

For `app/init.atm` (`gpio`, `ir`, `debug`, no `espnow`), the image is
357 KB with 18 KB of static RAM; a program that also imports `espnow`
links the Wi-Fi stack, and its image is about 980 KB.

## Modules

| Module | Functions | Events |
|---|---|---|
| `clock` | `clock.now` (the time since boot, in the unit of the build: µs, or ms with `clock=:ms`) | the time |
| `gpio` | `setup`/`mode`, `read`, `write`, `watch`, `unwatch`, `read_adc`, `setup_pwm`, `attach_pwm`, `detach_pwm`, `stop_pwm`, `write_pwm`, `fade_pwm` | `:gpio.change [pin,value,edge,time]`, `:gpio.pwm_fade_end [channel,time]` |
| `pcnt` | `setup(unit, pin_a [,options])`, `read`, `clear`, `watch`, `unwatch`, `stop` | `:pcnt.reach [unit,count,time]` |
| `uart` | `start(port [,options])`, `stop`, `write`, `stats` | `:uart.recv [port,data,time]`, `:uart.send [port,bytes,time]`, `:uart.stop [port,reason,time]` |
| `ir` | `start(pin [,options])`, `stop`, `stats` | `:ir [protocol,address,command,raw,bits,repeat,time]` |
| `espnow` | `init`, `stop`, `add_peer`, `send`, `get_mac`, `get_channel`, `set_channel` | `:espnow.recv [mac,data,time]`, `:espnow.send [mac,status,time]`, `:espnow.stop [reason,time]` |
| `wifi` | `connect(ssid [,password [,options]])`, `disconnect`, `stop`, `scan([options])`, `start_ap(ssid [,password [,options]])`, `stop_ap`, `status`, `info`, `get_mac`, `get_channel` | `:wifi.connected [ssid,bssid,channel,time]`, `:wifi.disconnected [ssid,bssid,reason,time]`, `:wifi.got_ip [ip,netmask,gateway,changed,time]`, `:wifi.lost_ip [time]`, `:wifi.scan [aps,status,time]`, `:wifi.ap.connected [mac,aid,time]`, `:wifi.ap.disconnected [mac,aid,reason,time]`, `:wifi.ap.sta_ip [mac,ip,time]` |
| `preferences` | `open`/`begin`, `close`, `commit`, `put_int`, `get_int`, `put_bool`, `get_bool`, `put_string`, `get_string`, `is_key`, `remove`, `clear` | |
| `sleep` | `deep(duration\|options)`, `light(duration\|options)`, `cause`, `causes`, `wakeup_pins`, `reset_reason`, `rtc_put_int`/`rtc_get_int`, `rtc_put_bool`/`rtc_get_bool`, `rtc_put_string`/`rtc_get_string`, `rtc_is_key`, `rtc_remove`, `rtc_clear` | `:sleep.before [mode,duration,time]`, `:sleep.wake [cause,causes,pins,slept,time]` |
| `ble` | `start([config])`, `stop`, `advertise([options])`, `stop_advertise`, `set`, `get`, `disconnect`, `get_mac`, `scan([options])`, `stop_scan`, `stats`, `connect(addr [,options])`, `services`, `read`, `write`, `subscribe`, `unsubscribe` | `:ble.connected [conn,addr,role,time]`, `:ble.disconnected [conn,addr,role,reason,time]`, `:ble.write [conn,uuid,data,time]`, `:ble.subscribe [conn,uuid,notify,indicate,time]`, `:ble.mtu [conn,mtu,time]`, `:ble.adv [addr,rssi,name,uuids,data,connectable,time]`, `:ble.scan [status,time]`, `:ble.client.read [conn,uuid,data,status,time]`, `:ble.client.write [conn,uuid,status,time]`, `:ble.client.subscribe [conn,uuid,on,status,time]`, `:ble.client.notify [conn,uuid,data,indication,time]` |
| `debug` | `meminfo` (heap, stack, static RAM, flash), tasks `Mem([period])` (prints RAM, heap, stack and flash, used of total, at each period: a duration or an event, 1s by default) and `Fps([period])` | |

The arguments, the results and the events are in [api.md](api.md). An invalid
argument, or a failure of ESP-IDF, raises an error with a message such
as `gpio.write : GPIO pin 34 cannot be used as output`, which `catch`
takes.

### Wi-Fi (`env/wifi.atm`), ESP-NOW, and the shared radio

`:wifi.scan` gives a `status`: `"success"` (then `aps` is the list, and
an empty list means that no network was found), `"stopped"` (`wifi.stop`
or a sleep ended the scan) or `"fail"` (ESP-IDF failed it); `aps` is
`nil` unless `"success"`, so a program that ignores `status` fails
instead of taking an unfinished scan for an empty neighborhood.

`wifi` is non-blocking: `wifi.connect`, `wifi.scan`, and `wifi.start_ap`
return immediately and report state transitions through `:wifi.*` events
(and `:wifi.ap.*` for SoftAP clients, which are subtags of both `:wifi.ap`
and `:wifi`). Reconnection policy is left to the Atmos program (e.g., a
`loop` around `watching :wifi.disconnected { ... }` with a backoff timer).

`wifi` and `espnow` share the ESP32 Wi-Fi radio and can be imported together:

- Both initialize `esp_netif`, the default event loop, and `esp_wifi`
  idempotently in whichever order they are started.
- Starting SoftAP (`wifi.start_ap`) while STA or ESP-NOW is active switches
  the radio to `WIFI_MODE_APSTA`; `wifi.stop_ap` drops back to
  `WIFI_MODE_STA` without interrupting STA or ESP-NOW.
- While STA is associated to an AP, the AP dictates the radio channel, so
  ESP-NOW peers must operate on that same channel (`wifi.get_channel()`,
  which reports the same physical radio channel as `espnow.get_channel()`).
  Pass `[power_save="none"]` to `wifi.connect` if you want low-latency
  ESP-NOW reception while connected to an AP.
- The radio is shared: each module marks it as used when it starts, and
  it turns off only when the last one stops (`drv/esp32/radio.c`).
  `wifi.stop()` ends STA, SoftAP and scan, but not ESP-NOW;
  `espnow.stop()` ends ESP-NOW, but not Wi-Fi.
- A stop always tells the program, once, so that a task in `watching`
  or in an `await` does not wait forever: `wifi.stop()` emits
  `:wifi.scan [status="stopped"]` for a scan in progress, `:wifi.ap.disconnected
  [reason=8]` for each SoftAP client (as `wifi.stop_ap()` does), and
  `:wifi.disconnected [reason=8]` if STA was connecting or connected;
  the events that ESP-IDF posts afterwards for the same are dropped.
  `espnow.stop()` emits
  `:espnow.stop [reason="stopped"]` (ESP-NOW has no connection, so this
  is its only sign of an end). `espnow.stop()` forgets the peers;
  `espnow.init()` starts ESP-NOW and the radio again.
- Programs that do not import `env/wifi.atm` or `env/espnow.atm` do not
  link the Wi-Fi stack.

Manual board test programs are provided in `app/tst/`:
`app/tst/wifi_scan.atm`, `app/tst/wifi_sta.atm`, `app/tst/wifi_ap.atm`, and
`app/tst/wifi_espnow.atm`. With two boards, one program on each:
`app/tst/pair_espnow_ping.atm` and `app/tst/pair_espnow_pong.atm`
(ESP-NOW), `app/tst/pair_wifi_sta.atm` and `app/tst/pair_wifi_ap.atm`
(Wi-Fi with no router, and ESP-NOW on its channel).

### BLE (`env/ble.atm`)

`ble` makes the board a BLE peripheral (a GATT server, declared once in
`ble.start`), advertises, scans, and connects to peripherals as a
central (a GATT client: `ble.connect` discovers the services of the
peer before `:ble.connected`; reads, writes and subscriptions run one at
a time per connection, in order). The values of the
characteristics live in the driver (`drv/esp32/ble.c`, over NimBLE): the
host of NimBLE answers the reads of a client in its own task, at once,
which the program, between its steps, could not; writes, subscriptions
and connections come as events. As every module, `ble.stop` tells the
program of all it ends, and sleep and the end of the program call it.

The build has Bluetooth on (`esp32/sdkconfig.defaults`: NimBLE, BLE only,
no pairing); a program that does not import `env/ble.atm`
does not link it, and `drv/esp32/main.c` gives the memory reserved for the
controller back to the heap at boot. An `esp32/sdkconfig` made before
BLE has Bluetooth off: delete it once, so that the defaults apply.

Manual board test programs: `app/tst/ble_peripheral.atm` (with a phone
app such as nRF Connect), and, with two boards,
`app/tst/pair_ble_adv.atm` and `app/tst/pair_ble_scan.atm` (advertise
and scan), `app/tst/ble_peripheral.atm` and `app/tst/pair_ble_central.atm`
(connect).

### Sleep (`env/sleep.atm`)

`sleep` provides both **deep sleep** (CPU and SRAM power off; wakes by
rebooting from `app_main`) and **light sleep** (CPU pauses; RAM and all
Atmos tasks resume where they left off). Multiple wakeup sources
(`duration`, `ext0`, `ext1`, and `gpio` for light sleep) act as a hardware
`par_or`—whichever trigger fires first wakes the chip:

- Durations use Atmos clock literals (e.g. `sleep.deep(30s)`,
  `sleep.light(500ms)`) and scale automatically with `A_CLOCK_US`.
- Both `sleep.deep` and `sleep.light` validate all options first, then
  broadcast `:sleep.before` globally (`emit @:global`) so concurrent tasks
  can flush state or run `defer` cleanup before sleeping.
- `sleep.rtc_*` stores up to 32 keys (int, bool, or strings up to 63 bytes)
  in checksummed `RTC_DATA_ATTR` slow SRAM—surviving deep sleep with zero
  flash wear and auto-clearing on cold boot.
- On the original ESP32, `ext0`, `ext1`, and `isolate` require RTC GPIOs
  (`0, 2, 4, 12–15, 25–27, 32–39`).
- `sleep.deep` and `sleep.light` enter sleep immediately without waiting for
  peripherals to drain: any recent or same-reaction serial output (`print`,
  including inside `:sleep.before`) or in-flight peripheral activity
  (Wi-Fi/ESP-NOW, PWM, RMT) may be cut off. Keep `:sleep.before` handlers to
  synchronous state or shutdown work (e.g. `sleep.rtc_put_*`).
- The radios do not survive a sleep (ESP-IDF requires them stopped before
  it). Right after `:sleep.before`, in which they still work, sleep stops
  every radio that the program imports: each such module registers its
  stop in `esp32.radios`, so sleep links none that the program does not
  use. After a light sleep, `:wifi.disconnected` and `:espnow.stop
  [reason="sleep"]` come after `:sleep.wake`, and the program starts the
  radios again (`wifi.connect`, `espnow.init`), as it reconnects.

Manual board test programs are provided in `app/tst/`: `app/tst/sleep_deep.atm` and
`app/tst/sleep_light.atm`. On the host, `tst/radio.atm` tests the radios
with sleep.

## Differences from the Lua version

- There is no `require`: the program imports the modules it uses, as
  `val gpio = import "../env/gpio.atm"`, each a table.
- A pin change is `:gpio.change` (was `"gpio"`), and the end of a fade
  `:gpio.pwm_fade_end` (was `"gpio.pwm_fade"`); both are subtags of
  `:gpio`, which awakes on either.
- `:ir` gives `raw` as an integer, not as a hexadecimal string: integers
  have 64 bits.
- `preferences` has one namespace open at a time, used through the
  module; its functions, as those of every module, give `nil` (a failure
  raises an error), not `true` or a handle with methods. A `get_*` of
  an absent key gives its `default`, or `nil` with no default (not `0`,
  `false` or `""`).
- `debug.Fps` counts the steps of the clock in a second. The Lua clock
  stepped all the time; this one waits for the next timer or event, so
  the count is low when nothing happens. The environment counts them
  (the sleeps that moved the time): an `await :clock` would make the
  board wake at every unit of the clock.
- `pin` is a keyword of Atmos, and cannot name a variable or parameter.

## Numeric options

The compiler has three build options for small targets; the runtime, the
generated C and the drivers must be built with the same ones. The
compiler reads them from a `.cfg` (the field `atm`), not from the
environment of the shell. The builds of this repository write them in
the `env.cfg` of a copy of the environment: `esp32/main/CMakeLists.txt`
in its build directory, and the `Makefile` in `build-host/env-opts/`
(after a change of the options, `make clean`). A program built by hand
takes them in a `.cfg` beside it, as `atm = [clock=:ms]`:

| Option | Board (`idf.py -D...=ON`) | Host (`make test`) | Effect |
|---|---|---|---|
| reals of 32 bits | `ATMOS_REAL_FLOAT` *(default ON)* | `ATMOS_FLOAT=32` | a real is a C `float`, in the FPU of the ESP32 |
| integers of 32 bits | `ATMOS_INT_32` | `ATMOS_INTEGER=32` | with 32-bit reals, a value has 8 bytes instead of 16 |
| time in milliseconds | `ATMOS_TIME_MS` | `ATMOS_CLOCK=ms` | timers, the time emitted and the `time` of the events are in ms |

The checks of `pin` are an option too: `idf.py -DATMOS_PIN=unchecked`
or `-DATMOS_PIN=off` (`atm = [pin=:unchecked]` in a `.cfg` on the host). With `off`, `pin`
only holds tasks and pools, and cycles are not collected. For
`app/ultrat.atm`, `off` shrinks our component from 215219 to 198269
bytes (with the three options above too, to 161172).

With 32-bit integers, use milliseconds: a time since boot in
microseconds wraps after 35 minutes (in ms, after 24 days), and the
`raw` of an IR frame above `0x7FFFFFFF` wraps to a negative number. For
`app/init.atm`, the three options together shrink our component from
159642 to 134224 bytes and the static RAM by 912 bytes.

## Reactions that do not await

A reaction runs until every task awaits again. On the board it runs in
the main task, at the same priority as the idle task of FreeRTOS, so a
loop with no `await` (or a long computation) keeps the idle task from
running: after 5 seconds the task watchdog prints a warning (it does not
reset the board). The Lua version has the same limit. A long loop should
await a short time from time to time, as `await(1ms)`, which blocks the
main task for a tick of FreeRTOS (`await(0)` does not: it ends at once,
in the same reaction).

## Testing on the host

`make test` (or `ATMOS_ASAN=1 make test`, which also fails on a leak)
builds each `tst/<t>.atm` (and `app/init.atm`, as `init`)
with the drivers of `drv/host/`, runs it with `tst/<t>.script` as its
input, and compares what it prints with `tst/<t>.out`. The clock is
virtual: a wait jumps to the next timer, fade or line of the script, so
a test runs at once and prints the same every time. A script has one
line per input:

```
# <ms since boot> <input>
100   pin 4 1                               # a pin goes to a level
2500  ir nec 0x00 0x45 [repeat]             # an IR frame
300   espnow 24:0a:c4:05:06:07 PING         # an ESP-NOW message
0     wifi ap_add LabNet aa:bb:cc:dd:ee:01 -45 6 wpa2   # visible AP for scan
250   wifi connected LabNet aa:bb:cc:dd:ee:01 6         # STA associated
300   wifi got_ip 192.168.1.42 255.255.255.0 192.168.1.1 [changed]
400   wifi lost_ip                                      # STA lost IP
450   wifi disconnected 8 [LabNet aa:bb:cc:dd:ee:01]    # STA disconnected
500   wifi ap_connected de:ad:be:ef:00:01 1             # client joined SoftAP
520   wifi ap_sta_ip de:ad:be:ef:00:01 192.168.4.2      # SoftAP client got IP
600   wifi ap_disconnected de:ad:be:ef:00:01 1 8        # client left SoftAP
100   ble connect 1 aa:bb:cc:dd:ee:01                   # a central connects
300   ble write 1 6e400002-b5a3-f393-e0a9-e50e24dcca9e 1   # it writes
250   ble subscribe 1 6e400003-b5a3-f393-e0a9-e50e24dcca9e 1 0
400   ble disconnect 1 0x13                             # it leaves
1500  ble adv 11:22:33:44:55:66 -60 1 name=thermo data=T21   # heard by a scan
0     ble peer aa:bb:cc:dd:ee:10 180f 2a19 rn d         # a peripheral for ble.connect
1500  ble notify aa:bb:cc:dd:ee:10 2a19 c               # it notifies
0     sleep reset deepsleep                             # boot reset reason
0     sleep cause ext1                                  # boot wakeup cause
0     sleep wakeup_pin 32                               # ext1 wakeup pin
0     sleep rtc_int boots 4                             # pre-populated RTC key
100   pcnt 0 250                                        # pulse counter unit 0 += 250
150   uart 0 kp 0.34\r\n                                # incoming UART bytes/line
21000 quit                                  # nothing more happens
```

With `ESP32_HOST_TRACE` set, each action of the program on a driver is
printed as `[drv <ms>] ...`; with `ESP32_HOST_REALTIME` set, the clock
also sleeps for real.
