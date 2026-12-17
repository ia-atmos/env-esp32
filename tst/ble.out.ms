:before	false	ble.advertise : BLE is not started (ble.start)
:bad_uuid	false	ble.start : invalid UUID 'xyz'
:dup	false	ble.start : duplicated characteristic '6e400002-b5a3-f393-e0a9-e50e24dcca9e'
[drv 0ms] ble.start atmos-test (2 services, 3 characteristics)
:mac	24:0a:c4:00:00:03	:btn	0
:again	false	ble.start : BLE is already started
:unknown	false	ble.set : unknown characteristic 'abcd'
:too_long	false	ble.advertise : advertising data of 33 bytes (max 31)
[drv 0ms] ble.advertise
:connected	1	aa:bb:cc:dd:ee:01	100
[drv 100ms] ble.set 6e400003-b5a3-f393-e0a9-e50e24dcca9e 1
:mtu	1	247
[drv 200ms] ble.read 1 6e400003-b5a3-f393-e0a9-e50e24dcca9e -> 1
:subscribe	1	true	true	false
[drv 250ms] ble.set 6e400003-b5a3-f393-e0a9-e50e24dcca9e 2
[drv 250ms] ble.notify 1 6e400003-b5a3-f393-e0a9-e50e24dcca9e 2
:write	1	true	1	300
:led	1	1
[drv 350ms] ble.read 1 6e400003-b5a3-f393-e0a9-e50e24dcca9e -> 2
:disconnected	1	aa:bb:cc:dd:ee:01	19	400
[drv 400ms] ble.advertise other data=xy (non-connectable)
[drv 900ms] ble.advertise
:connected	2	aa:bb:cc:dd:ee:02	1000
[drv 1000ms] ble.disconnect 2
:disconnected	2	aa:bb:cc:dd:ee:02	22	1000
:no_conn	false	ble.disconnect : no such connection (2)
[drv 1000ms] ble.scan active
:busy	false	ble.scan : a scan is in progress
:adv	11:22:33:44:55:66	-60	thermo	1	181a	T21	true
:adv	11:22:33:44:55:77	-80	nil	0	nil	nil	false
:scan	done	3000
[drv 3000ms] ble.scan
[drv 3300ms] ble.stop_scan
:scan	stopped	3300
[drv 3300ms] ble.advertise
:connected	3	aa:bb:cc:dd:ee:03	3600
[drv 3600ms] ble.scan active
[drv 3600ms] ble.stop
[drv 3600ms] sleep.light duration=1000ms
:disconnected	3	aa:bb:cc:dd:ee:03	22	3600
:scan	stopped	3600
:after_sleep	false	ble.advertise : BLE is not started (ble.start)
[drv 4610ms] ble.start atmos (1 services, 1 characteristics)
[drv 4610ms] ble.advertise
:connected	4	aa:bb:cc:dd:ee:04	5000
:end	0
[drv 5100ms] ble.stop
