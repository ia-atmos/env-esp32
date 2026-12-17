:tick	0	1
:tick	1	2
:tick	2	3
:tick	3	4
:tick	4	5
[drv 5ms] gpio.setup 4 input
[drv 5ms] gpio.watch 4 rising
:wake	4	7	7
:after	15
[drv 15ms] gpio.unwatch 4
:subms	ms_clock
