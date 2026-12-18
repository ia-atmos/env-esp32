[drv 0ms] gpio.setup 17 output
[drv 0ms] gpio.setup 16 output
[drv 0ms] gpio.setup 4 output
[drv 0ms] gpio.watch_adc count=3 period=10000
scan1	10	500	1200	110	3900	770
scan2	20	3800	1200	400
[drv 20ms] gpio.unwatch_adc 34
after_unwatch34	30	nil	1200	110
[drv 30ms] gpio.setup 17 output
[drv 30ms] gpio.setup 16 output
[drv 30ms] gpio.setup 4 output
[drv 30ms] gpio.watch_adc count=2 period=10000
subset	40	nil	220	550	1200
catch	false	gpio.watch_adc : GPIO pin 18 is not supported by ADC
catch	false	gpio.watch_adc : period must be at least 100 us
catch	false	gpio.watch_adc : mux pin 34 cannot be used as output
catch	false	gpio.watch_adc : mux channel 4 out of range (0..3)
catch	false	gpio.watch_adc : mux pin 4 conflicts with ADC pin
catch	false	gpio.watch_adc : options.channels requires options.mux
[drv 40ms] gpio.unwatch_adc all
