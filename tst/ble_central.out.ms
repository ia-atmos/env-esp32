:before	false	ble.connect : BLE is not started (ble.start)
[drv 0ms] ble.start atmos (0 services, 0 characteristics)
[drv 0ms] ble.connect 11:22:33:44:55:66
:busy	false	ble.connect : a connection is in progress
:disconnected	nil	11:22:33:44:55:66	central	62	1000
[drv 1000ms] ble.scan active
[drv 1000ms] ble.stop_scan
[drv 1000ms] ble.connect aa:bb:cc:dd:ee:10
:scan	stopped
:connected	100	aa:bb:cc:dd:ee:10	central	1030
:service	180f	1
:char	2a19	true	false	true	false
:service	6e400001-b5a3-f393-e0a9-e50e24dcca9e	2
:char	6e400002-b5a3-f393-e0a9-e50e24dcca9e	false	true	false	false
:char	6e400003-b5a3-f393-e0a9-e50e24dcca9e	true	false	true	false
:unknown	false	ble.read : the peer has no characteristic 'abcd'
:no_read	false	ble.read : '6e400002-b5a3-f393-e0a9-e50e24dcca9e' is not readable
:no_notif	false	ble.subscribe : '6e400002-b5a3-f393-e0a9-e50e24dcca9e' does not notify
:no_conn	false	ble.read : no connection 7 to a peripheral
[drv 1030ms] ble.read 100 2a19
[drv 1030ms] ble.write 100 6e400002-b5a3-f393-e0a9-e50e24dcca9e 1
[drv 1030ms] ble.read 100 6e400003-b5a3-f393-e0a9-e50e24dcca9e
:read	100	2a19	d	success
:write	100	true	success
:read	100	6e400003-b5a3-f393-e0a9-e50e24dcca9e	0	success
[drv 1030ms] ble.subscribe 100 6e400003-b5a3-f393-e0a9-e50e24dcca9e
:subscribe	100	true	true	success
:notify	100	true	1	false	1500
[drv 1500ms] ble.unsubscribe 100 6e400003-b5a3-f393-e0a9-e50e24dcca9e
:subscribe	100	true	false	success
:disconnected	100	aa:bb:cc:dd:ee:10	central	19	2000
[drv 2000ms] ble.connect 11:22:33:44:55:77
[drv 2100ms] ble.stop
:disconnected	nil	11:22:33:44:55:77	central	22	2100
[drv 2110ms] ble.start atmos (0 services, 0 characteristics)
[drv 2110ms] ble.connect aa:bb:cc:dd:ee:10
:connected	101	aa:bb:cc:dd:ee:10	central	2140
[drv 2140ms] ble.stop
:disconnected	101	aa:bb:cc:dd:ee:10	central	22	2140
:end
