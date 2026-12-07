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

## Modules

`clock`, `gpio` (digital I/O, pin changes, ADC, PWM with fades), `ir`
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
