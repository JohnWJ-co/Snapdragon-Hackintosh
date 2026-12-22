# USB 3 receive policy and interrupt polling on the Yoga Slim 7x

Even at 5 Gb/s, some controllers limited sequential reads to about 24 MB/s and Gigabit Ethernet reception to about 305 Mbps. Check that the device itself enumerates at SuperSpeed. USB 2 cabling and USB4 PCIe tunnels are outside this change.

On P0/P1, the driver clears only GRXTHRCFG.PKTCNTSEL on a halted, unconfigured DWC3.1 host matching the measured revision, port, queue and register state. Burst length and packet count are preserved. Run `sysctl -n debug.x1e_usb_rx` to check b2 (P0) or b3 (P1). A verified change reports state=8 and post=f30000. Until the first runtime readback, live=0.

Once live=f30000, a delivered IR1 callback with a pending interrupt starts or refreshes a window of up to four 250 µs sleeps. Idle polling returns to 1 ms. The active_us field shows the configured interval. Sustained transfers can increase wakeups. Long-term power use was not measured. No new boot arguments.

Earlier integrated builds on P0 with an ASM2464PD behind a 05e3:0626 hub improved the median rate for serial 1 MiB reads from 23.95 to 265.06 MB/s. In a single boot with an AX88179A, a 64 MiB LAN receive test over one TCP stream measured 306.88 Mbps at 1 ms and 945.81 Mbps at 250 µs. Only idle initialization was checked on P1.
