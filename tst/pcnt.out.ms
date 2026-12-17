[drv 0ms] pcnt.setup 0 a=21 b=22 mode=x2 pull=up invert=1 glitch=1000
[drv 0ms] pcnt.setup 1 a=18 b=19 mode=x4 pull=up invert=0 glitch=1000
[drv 0ms] pcnt.setup 2 a=34 mode=rising pull=none invert=0 glitch=1000
:read	-50	100	0
[drv 150ms] pcnt.watch 1 250
:reach1	1	250	200	300
[drv 200ms] pcnt.watch 0 -100
:reach0	0	-100	300	-130
[drv 300ms] pcnt.clear 1
[drv 300ms] pcnt.unwatch 1
:after	500
[drv 400ms] pcnt.stop 2
:catch	false	pcnt.read : PCNT unit 2 is not set up (call pcnt.setup first)
:catch	false	pcnt.setup : invalid PCNT unit 8 (expected 0..7)
:catch	false	pcnt.setup : GPIO pin 34 has no internal pull resistor
:catch	false	pcnt.setup : pin_a and options.pin_b must be different
:catch	false	pcnt.setup : invalid quadrature options.mode 'both' (expected x1, x2 or x4)
:catch	false	pcnt.setup : options.glitch_ns must be <= 12787 ns
[drv 400ms] pcnt.stop 0
[drv 400ms] pcnt.stop 1
