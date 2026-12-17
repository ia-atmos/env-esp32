[drv 0ms] uart.start 0 baud=115200 lines=1
[drv 0ms] uart.start 1 baud=9600 lines=0
[drv 0ms] uart.write 0 ready\n
:sent	6	0	6	0
:line1	0	kp 0.34	120
:line2	0	go	200
:raw	1	RAW123	250
:stats0	14	6	0	0
[drv 250ms] uart.stop 1 stopped
:stopped	1	stopped	250
:catch	false	uart.start : invalid UART port 3 (expected 0..2)
:catch	false	uart.start : UART port 0 is already started
:catch	false	uart.start : UART port 1 requires options.tx and/or options.rx
:catch	false	uart.start : GPIO pin 34 cannot be used as TX
:catch	false	uart.write : UART port 1 is not started (call uart.start first)
[drv 260ms] uart.stop 0 quit
