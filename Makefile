# Host build: an Atmos program of this repository, compiled by
# ia-atmos/lang with the drivers simulated on the host (drv/host/), to
# test with no board. The board build is ESP-IDF, in esp32/.
#
#   make host       builds app/init.atm into build-host/init
#   make test       runs tst/*.atm, app/init.atm and app/ultrat.atm
#   ATMOS_ASAN=1 make test     the same, with the address sanitizer (leaks)
#   ATMOS_CLOCK=ms make test   the same, with a numeric option (below)
#
# The environment is the directory env/ (env/env.atm, and env/env.cfg
# with the drivers of the host), given to the compiler with --env. The
# compiler is the submodule ext/lang (or LANG_DIR=<checkout>), which
# must be built first: `git submodule update --init ext/lang` and
# `make -C ext/lang`. It runs from the root of the repository (the
# traces of errors name tst/<t>.atm), and keeps its C cache in build/.

LANG_DIR ?= ext/lang
ATMOS    := $(abspath $(LANG_DIR))/atmos

DRV   := drv/drv.h drv/err.c drv/src.c drv/host/host.c
ENVS  := $(wildcard env/*.atm) env/env.cfg

BUILD := build-host
DEBUG := $(if $(ATMOS_ASAN),--debug=asan)

# The numeric options of the build (ATMOS_FLOAT=32, ATMOS_INTEGER=32,
# ATMOS_CLOCK=ms), which the compiler only reads from a .cfg: with any,
# the environment is a copy of env/env.atm in $(BUILD)/env-opts/, whose
# env.cfg requires them (as esp32/main/CMakeLists.txt does for the board).
comma := ,
OPTS := $(strip $(if $(filter ms,$(ATMOS_CLOCK)),clock=:ms) \
                $(if $(filter 32,$(ATMOS_INTEGER)),integer=32) \
                $(if $(filter 32,$(ATMOS_FLOAT)),float=32))
ifeq ($(OPTS),)
ENV_DIR := env/
else
ENV_DIR := $(BUILD)/env-opts/
$(shell mkdir -p $(ENV_DIR) && cp env/env.atm $(ENV_DIR) && \
    printf '[\n    cc  = [inc=["$(CURDIR)/drv"], src=["$(CURDIR)/drv/err.c", "$(CURDIR)/drv/src.c", "$(CURDIR)/drv/host/host.c"]],\n    atm = [$(subst $(eval) ,$(comma) ,$(OPTS))],\n]\n' \
    > $(ENV_DIR)env.cfg.new && \
    (cmp -s $(ENV_DIR)env.cfg.new $(ENV_DIR)env.cfg || mv $(ENV_DIR)env.cfg.new $(ENV_DIR)env.cfg))
endif

# $(call atmos,<program>,<executable>)
atmos = $(ATMOS) --env=$(ENV_DIR) $(DEBUG) --emit=exe:$(2) $(1)

all: host

host: $(BUILD)/init

$(BUILD)/init: app/init.atm $(ENVS) $(DRV)
	@mkdir -p $(BUILD)
	$(call atmos,$<,$(BUILD)/init)

$(BUILD)/tst/init: app/init.atm $(ENVS) $(DRV)
	@mkdir -p $(BUILD)/tst
	$(call atmos,$<,$(BUILD)/tst/init)

$(BUILD)/tst/ultrat: app/ultrat.atm app/ultrat/*.atm $(ENVS) $(DRV)
	@mkdir -p $(BUILD)/tst
	$(call atmos,$<,$(BUILD)/tst/ultrat)

$(BUILD)/tst/%: tst/%.atm $(ENVS) $(DRV)
	@mkdir -p $(BUILD)/tst
	$(call atmos,$<,$(BUILD)/tst/$*)

# Each tst/<t>.atm runs with tst/<t>.script (if any) as its input, and
# its output must be tst/<t>.out (tst/<t>.out.ms with ATMOS_CLOCK=ms,
# where the times print in milliseconds). The tests `init` and `ultrat`
# are app/init.atm and app/ultrat.atm. A change of the options needs a
# `make clean`, since the executables do not depend on them.
TSTS := $(wildcard tst/*.atm) tst/init.atm tst/ultrat.atm

test: $(TSTS:tst/%.atm=$(BUILD)/tst/%)
	@for t in $(TSTS:tst/%.atm=%); do \
	    s=tst/$$t.script; [ -f $$s ] || s=/dev/null; \
	    ESP32_HOST_TRACE=1 ESP32_HOST_SCRIPT=$$s $(BUILD)/tst/$$t \
	        > $(BUILD)/tst/$$t.out 2>&1; \
	    o=tst/$$t.out; \
	    if [ "$$ATMOS_CLOCK" = ms ]; then \
	        [ -f $$o.ms ] && o=$$o.ms; \
	    fi; \
	    if diff -u $$o $(BUILD)/tst/$$t.out; then \
	        echo "ok   $$t"; \
	    else \
	        echo "FAIL $$t"; exit 1; \
	    fi; \
	done

clean:
	rm -rf $(BUILD) build

.PHONY: all host test clean
