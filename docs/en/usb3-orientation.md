# USB 3 on the USB-C ports of the Yoga Slim 7x

The firmware sets up the QMP combo PHY and the PS8830 retimer of a port once, for whatever is plugged in at boot. After that, a plug inserted the other way round came up without USB 3 on the lower-left and right ports, and so did any plug that followed a display on the same port. A dock then ran at 480 Mb/s with its network adapter on USB 2.

`X1EUsbRoute.h` now sets both chips up again for every plug, on all three ports, before the driver acknowledges the plug to the Type-C controller. It is part of the display driver and needs the boot argument `x1e-typec-pan=3`. The reset pins and register values are those of the 83ED. Other models have not been tested.

| Event | What the driver does |
| --- | --- |
| USB 3 plug, with or without two DP lanes | Selects the lanes for this orientation, restarts the PHY and connects the retimer. If a USB 3 device is already connected, it changes nothing |
| Unplugged | Stops the PHY, resets the retimer through its reset pin, leaves it disconnected and starts the PHY again |
| Four-lane display or USB4 | Disables the USB 3 root port, switches the controller's pipe clock to the crystal and stops the PHY. Then the other driver takes the lanes. USB 3 comes back when the port is free |

Each of these steps answers a fault seen on the 83ED:

- With only the lane selection changed, the lower-left port still came up at 480 Mb/s when reversed. With the PHY restarted as well it reaches 5 Gb/s.
- After a four-lane display, a port found no USB 3 device in either orientation. Restarting or resetting the PHY did not help. Resetting the retimer did.
- After a display, the upper-left controller stopped responding, USB 2 included, until the next boot. `GSTS` showed a register access timeout. That the system had written to the root port while its clock was stopped is inferred.

## Verification

From `tools/stage1-kc/native-display`, run `clang++ -std=c++17 -O1 -fsanitize=address,undefined test_usb_route.cpp -o /tmp/test-usb-route && /tmp/test-usb-route`.

On the laptop, `sysctl -n debug.x1e_flip_status` prints one line per port: the last plug, the result and the live registers. `started`, `linked`, `same` and `parked` are good results. The driver retries anything else for about 5 s. `reset=1` means that the retimer was reset, `reset=-1` that its pin did not follow. Check the speed of the network adapter in System Information.

**Measured on December 26** (83ED, 26C60, `X1E_USB4=1`), with a dock that has a Gigabit Ethernet adapter: 11 plugs on the three ports, in both orientations, and the adapter ran at 5 Gb/s every time. Five of them came after a display on the same port. With the previous driver, a reversed plug reached 5 Gb/s on the upper-left port only.

**Still open.** On the lower-left port, reversed, the USB 2 side of the dock failed to start once and came back after a reconnect. On the right port, reversed, the retimer missed the orientation bit on the first write twice. The retry 0.2 s later succeeded both times.
