# Atmos on the ESP32

This repository runs [Atmos](https://github.com/ia-atmos/lang) programs
on the ESP32: a program is compiled to C by ia-atmos/lang and runs over
an environment of Atmos modules (`env/`) and drivers in C (`drv/`).

| | |
|---|---|
| State | tested on the host; builds for the board; not yet run on it |
| Programs | `app/init.atm`, `app/ultrat.atm`, manual tests in `app/tst/` |
| Environment | `env/env.atm` (`--env=env/`) and one module per driver, over `drv/` |
| Build | `make test` (host), `cd esp32 && idf.py build` (board) |

## Build, test, flash

Prerequisites: a C compiler and make (host), and ESP-IDF v6 (board).

```bash
git submodule update --init ext/lang    # ia-atmos/lang: the compiler and the runtime
make -C ext/lang
make test                               # tst/*.atm and app/*.atm, on the host
cd esp32 && idf.py -p /dev/ttyUSB0 build flash monitor
idf.py -DATMOS_APP=$PWD/../app/tst/wifi_scan.atm build    # another program
```

### Two boards, two programs

Each board gets a build directory of its own (`-B`), which keeps its
program (`ATMOS_APP`), its options (`ATMOS_TIME_MS`, ...), the C that the
compiler emits and the image: building or flashing one never touches the
other. The configuration of ESP-IDF (`esp32/sdkconfig`, made from
`esp32/sdkconfig.defaults`) is the same for both. As an example, the BLE
pair: a peripheral, and a central that connects to it.

```bash
cd esp32
# once per build directory: the program (and options) are remembered
idf.py -B build-a -DATMOS_APP=$PWD/../app/tst/pair_ble_central.atm build
idf.py -B build-b -DATMOS_APP=$PWD/../app/tst/ble_peripheral.atm build

# then, each in a terminal of its own, at the same time
idf.py -B build-a -p /dev/ttyUSB0 flash monitor
idf.py -B build-b -p /dev/ttyUSB1 flash monitor
```

- The ports: `ls /dev/ttyUSB* /dev/ttyACM*` with each board plugged in.
- An option is per build directory too, as
  `idf.py -B build-a -DATMOS_TIME_MS=ON build`, until `-DATMOS_TIME_MS=OFF`.
- Build one directory at a time, or start them a few seconds apart: the
  configure step of both writes `esp32/sdkconfig` and may build the
  compiler (`ext/lang`). Flashing and monitoring at the same time is fine.
- `esp32/sdkconfig.defaults` only fills what `esp32/sdkconfig` does not
  have yet. After a change of the defaults (as BLE central, which a
  `sdkconfig` made before it lacks: `undefined reference to
  ble_gattc_...`), delete `esp32/sdkconfig` once, and build again.

## Modules

`clock`, `gpio` (digital I/O, pin changes, ADC, PWM with fades), `pcnt`
(pulse counter and quadrature encoder), `uart` (hardware serial ports), `ir`
(NEC, Samsung, Sony and LG receiver), `espnow`, `wifi` (station,
SoftAP, scan), `ble`, `preferences` (NVS), `sleep` (deep, light, RTC
memory) and `debug`.

## Documentation

- [doc/api.md](doc/api.md): the functions and events of the modules.
- [doc/env.md](doc/env.md): the layers, the build options, the
  differences from the Lua version, and the tests on the host.
- [doc/board.md](doc/board.md): what to check on the board.

## History

The repository began as the Lua implementation of Atmos on the ESP32
(a Lua 5.5 VM over ESP-IDF), by Pedro Valle, over Francisco Sant'Anna's
[lua-atmos/atmos](https://github.com/lua-atmos/atmos) and
[fsantanna/f-streams](https://github.com/fsantanna/f-streams), in
Pedro's ports to Lua 5.5 ([pgvalle/atmos](https://github.com/pgvalle/atmos),
[pgvalle/f-streams](https://github.com/pgvalle/f-streams)). The C
implementation replaced it; the Lua version is in the history of this
repository, before its removal, and in
[pgvalle-research/atmos-esp32](https://github.com/pgvalle-research/atmos-esp32).

## License

MIT License. See [LICENSE](LICENSE) for details.
