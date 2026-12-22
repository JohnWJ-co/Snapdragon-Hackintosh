# P0 dock orientation on the Yoga Slim 7x

After a plug reversal the PMIC reported the new orientation but the QMP and PS8830 selectors retained the boot orientation. USB 3 could fail to connect or Ethernet could fall back to USB 2. The tested configuration used `X1E_USB4=1`, `x1e-usb4=7`, `x1e-typec-pan=3` and automatic detection. The default USB4-off build excludes this switching path.

The auto worker handles P0 only. It requires an explicit open connector and at least 1.25 seconds of uninterrupted idle on both root ports, followed by consecutive USB and multifunction DP Pin D notifications with HPD low. It checks hardware state and aligns both selectors before enumeration. Other docks with this profile can match because device IDs are not yet available. A failed write or subsequent verification blocks further writes for this boot.

Before it touches QMP or the retimer, the worker requests P0 through `X1EUsb4PortClaimV1`. A busy display lock, an active display pipe, a saved route or a retained retimer prevents the switch. The worker returns only its temporary claim. If the return fails, it retries the return before any new switch.

A disconnected USB4 tree can remain on standby. P0 can hand it back for Pin D only after a confirmed detach, with no active traffic, an idle retimer and a matching selector profile saved before USB4. The worker shuts down the idle controller, checks the PHY restore and claims P0 again. Only this path may restore the saved mode from an all-zero retimer state, including on a same-orientation reconnect. Incomplete restoration after shutdown blocks switching until reboot.

## Verification

From `tools/stage1-kc/native-usb4`, run `clang++ -std=c++17 -O1 -fsanitize=address,undefined test_p0_orientation.cpp -o /tmp/test-p0 && /tmp/test-p0`. The host test uses the driver's readiness and orientation logic and the display connector arbiter. It models service calls, controller teardown and register access. It covers DP and USB4 handback to a dock, claim and release failures, a busy port, 100 reversals, 100 same-orientation reconnects and partial writes.

For a hardware comparison, first safely eject and remove storage. Leave Ethernet on the dock with no display attached. Test the dock alone, then after disconnecting a DP display, then after disconnecting an idle USB4 peer. Leave P0 open for about 10 seconds each time. Compare both plug orientations and a reconnect without reversing. Fast reconnects can miss the switch.

Check `sysctl -n debug.x1e_flip_status` for a **new** attempt. Code 40 confirms both readbacks, 44 skips I²C for an already matching QMP selector, 45 means the claim was denied and 46 indicates a failed return. Code 47 signals an unsafe handback or failed PHY restore. Code 48 indicates a retimer mode restore failure. Check the SuperSpeed hub and Ethernet adapter in System Information. Separately record whether the USB 2 hub obtains an address.

**Earlier hardware results.** Three reversals and one same-orientation reconnect reached 5 Gb/s. Both orientation 1 hot plugs failed USB 2 hub address assignment, even when no selector changed. Orientation 0 recovered. These measurements predate the ownership changes.

**Hardware retest after adding ownership checks.** On the 83ED, P0 moved from USB4 standby to a Pin D dock in orientation 1. The claimed-port mask changed from 3 to 2. The P1 NVMe device stayed mounted over a 40 Gb/s link. Both hubs enumerated, but Ethernet initially used USB 2 before the SuperSpeed hub appeared. After switching P0 to orientation 0 and back to 1, both changes returned code 40. Both hubs enumerated each time and Ethernet used SuperSpeed with 1000baseT full duplex. This run did not establish that intermittent USB 2 addressing failures are resolved. DP handback still needs a physical display. Other ports and USB-only docks are outside this path.
