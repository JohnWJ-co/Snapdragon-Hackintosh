# P0 dock orientation on the Yoga Slim 7x

After a plug reversal the PMIC reported the new orientation but the QMP and PS8830 selectors retained the boot orientation. USB 3 could fail to connect or Ethernet could fall back to USB 2. The tested configuration used `X1E_USB4=1`, `x1e-usb4=7`, `x1e-typec-pan=3` and automatic detection. The default USB4-off build excludes this switching path.

The auto worker handles P0 only. It requires an explicit open connector and at least 1.25 seconds of uninterrupted idle on both root ports, followed by consecutive USB and multifunction DP Pin D notifications with HPD low. It checks hardware state and aligns both selectors before enumeration. Other docks with this profile can match because device IDs are not yet available. A failed write or subsequent verification blocks further writes for this boot.

To reproduce, eject and remove storage, keep Ethernet attached and leave displays disconnected. Unplug for about 10 seconds, reverse the plug and reconnect. Run `sysctl -n debug.x1e_flip_status` for the last action. Code 40 confirms both readbacks. Code 44 means QMP already matched and I²C was skipped. Check actual hub and adapter speeds separately in System Information. A quick reconnect can miss the switch.

An earlier integrated build reached 5 Gb/s on three reversals and one same-orientation reconnect. Both orientation 1 hot plugs failed USB 2 hub address assignment. Orientation 0 recovered. Other ports, USB-only mode, external displays and handback after USB4 removal remain unverified.
