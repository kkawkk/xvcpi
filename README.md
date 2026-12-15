## Xilinx Virtual Cable Server for Raspberry Pi

[Xilinx Virtual Cable](https://github.com/Xilinx/XilinxVirtualCable/) (XVC) is a TCP/IP-based protocol that acts like a JTAG cable and provides a means to access and debug your FPGA or SoC design without using a physical cable.

A full description of Xilinx Virtual Cable in action is provided in the [XAPP1251 application note](https://www.xilinx.com/support/documentation/application_notes/xapp1251-xvc-zynq-petalinux.pdf).

**xvcpi** implements an XVC server to allow a Xilinx FPGA or SoC to be controlled remotely by Xilinx Vivado using the Xilinx Virtual Cable protocol. It listens on TCP port 2542.

The **xvcpi** server runs on a Raspberry Pi which is connected, using JTAG, to the target device. It bitbangs the JTAG signals on the Pi's GPIO pins (through [pigpio](https://abyz.me.uk/rpi/pigpio/)). The bitbanging code was originally extracted from [OpenOCD's](http://openocd.org) [bcm2835gpio.c file](https://github.com/arduino/OpenOCD/blob/master/src/jtag/drivers/bcm2835gpio.c).

Authors: Derek Mulcahy (https://github.com/derekmulcahy), https://github.com/strongleg, Carlos (https://github.com/carlosFPGA), Dhiru Kholia (https://github.com/kholia)

This is a fork of https://github.com/kholia/xvcpi, itself a clone of https://github.com/strongleg/xvcpi, https://github.com/carlosFPGA/xvcpi/ and https://github.com/derekmulcahy/xvcpi.


### Changes in this fork

- **Larger shift vectors**: the server accepts shifts of up to 32 KB (was 2 KB), so Vivado needs fewer network round trips. This matters most when programming SPI flash, which Vivado does in many small steps.
- **Option parsing fixed**: the pin options can be given in any order (before, each option also overwrote the pins after it), and `-v` turns on verbose output (before, it printed the usage and exited).
- **Shift lengths are checked**: a negative or too large length closes the connection instead of being used.
- **Ctrl+C exits cleanly** (before, the server kept running with pigpio shut down and logged an error for every GPIO write).
- **Makefile links on current Raspberry Pi OS** (libraries after the object file).
- **Faster GPIO**: the pins are written through pigpio's bank registers instead of `gpioWrite()` (which also sets the pin mode on every call). TCK never changes in the same write as TMS/TDI (switching together, the JTAG scan failed while a design ran in the FPGA), TMS/TDI are only written when they change, and after each change one read of the GPIO block waits until it is on the pins before the delay starts. The delay is an option (`-d`, default 10; was a fixed 50), as is the pin drive strength (`-s`).
- **No extra clocks**: a shift whose length is 25..31 bits mod 32 was clocked as a whole 32 bits, sending up to 7 extra TCK cycles to the target.
- **Transfer statistics**: when Vivado disconnects, the server prints how many shifts it did, their sizes, and how the time split between waiting for Vivado (network round trips), receiving data, clocking the GPIOs and sending results.


### Tested RPi Boards

- Raspberry Pi 4 Model B
- Raspberry Pi 1 Model B+


### Wiring

Note: The Raspberry Pi is a 3.3V device. Ensure that the target device and the Pi are **electrically compatible** before connecting them.

JTAG uses 4 signals, TMS, TDI, TDO and TCK. From the Raspberry Pi's side, TMS, TDI and TCK are outputs, and TDO is an input. A ground connection is also required: pin 9 is a conveniently placed GND.

The default pins (BCM GPIO numbers) are:

```
TMS = GPIO 4, TDI = GPIO 22, TCK = GPIO 17, TDO = GPIO 27
```

They match the `xc3sprog -c matrix_creator` pins. Other pins can be chosen with `-c` (TCK), `-m` (TMS), `-i` (TDI) and `-o` (TDO).

Note: XVC does not provide control of either SRST or TRST and **xvcpi** does not support a RST signal.

![Raspberry Pi GPIO header](docs/pi-gpio-header.png)

Image credit: Raspberry Pi Foundation. See also the [BCM numbering](docs/pi-gpio-bcm-numbering.png) (from [pinout.xyz](https://pinout.xyz/)) and the [pin table](docs/pi-gpio-pin-table.png).


### Build

```
sudo apt install pigpio git build-essential make
git clone https://github.com/kkawkk/xvcpi.git
cd xvcpi
make
```


### Usage

Start **xvcpi** on the Raspberry Pi (root is needed for GPIO access):

```
sudo ./xvcpi                                # default pins
sudo ./xvcpi -c 17 -m 4 -i 22 -o 27         # pins given explicitly, in any order
sudo ./xvcpi -v                             # verbose: log every command
sudo ./xvcpi -d 0                           # no delay after each pin change: fastest (see Speed)
sudo ./xvcpi -s 4                           # 4 mA drive strength on GPIO 0..27 (see Speed)
```

It prints the pins it uses at startup. Stop it with Ctrl+C.

In Vivado's Hardware Manager, select `Add Xilinx Virtual Cable (XVC)` and enter the IP address of the Pi:

![Adding the XVC in Vivado](docs/vivado-add-xvc.png)

Vivado connects to **xvcpi** through its `hw_server`. To let hw_server find **xvcpi** by itself, start it with:

```
hw_server -e 'set auto-open-servers xilinx-xvc:<xvcpi-server>:2542'
```

Or connect from the Vivado Tcl console:

```
connect_hw_server
open_hw_target -xvc_url <xvcpi-server>:2542
```

Documentation:

- [Xilinx XVC product guide (2014.3)](docs/xilinx-xvc-product-guide-2014.3.pdf): full instructions
- [XVC 1.0 protocol](docs/xvc-protocol.md)


### Speed

`-d` sets a busy-wait after each change of the pins (default 10 loop iterations), counted from when the change is on the pins. Lower is faster until the target or the wiring cannot keep up: then Vivado reports errors such as a wrong IDCODE or a failed program. Long jumper wires may need a larger delay, or slower edges: `-s` sets the drive strength of GPIO 0..27 (1..16 mA; Raspberry Pi OS uses 8) to reduce ringing and crosstalk. It applies to every pin in that range, the UART included. The statistics the server prints when Vivado disconnects show the rate reached (`time on GPIO ... kbit/s`).

Bitbanging GPIO over the network is slow compared with a USB JTAG cable. Loading a bitstream into the FPGA is reasonably quick, but programming SPI flash through Vivado takes many small round trips; a wired network connection to the Pi helps. If speed matters, use a USB JTAG cable (e.g. an FT2232H board with `xc3sprog` or `openFPGALoader`), or run `openFPGALoader` on the Pi itself to program the flash without the network.


### Alternative: xc3sprog on the Pi

`xc3sprog` can use the Pi's GPIO pins as a JTAG cable directly:

```
sudo apt-get install build-essential libusb-dev libftdi-dev wiringpi git cmake

git clone https://github.com/matrix-io/xc3sprog && cd xc3sprog
mkdir build && cd build
cmake ..
make
```

```
./xc3sprog -c matrix_creator -j
...
JTAG loc.:   0  IDCODE: 0x4ba00477  Desc:      ARM_Cortex-M3_r1p1-01rel0 Rev: E  IR length:  4
JTAG loc.:   1  IDCODE: 0x13722093  Desc:                        XC7Z010 Rev: A  IR length:  6
```

```
./xc3sprog -c matrix_creator -p 1 ~/top.bit
```


### Tips

If you see the `End of startup status: LOW` error message in Vivado, check the FPGA power supply's voltage and current ratings.


### GPIO documentation

- [Low Level Programming of the Raspberry Pi in C](http://www.pieter-jan.com/node/15)
- [BCM2835 ARM Peripherals](https://www.raspberrypi.org/app/uploads/2012/02/BCM2835-ARM-Peripherals.pdf)
- [GPIO pads control](https://es.scribd.com/doc/101830961/GPIO-Pads-Control2)
- [The comprehensive GPIO Pinout guide for the Raspberry Pi](https://pinout.xyz/)
- [BCM2835, BCM2836, BCM2837, BCM2837B0, BCM2711 documentation](https://www.raspberrypi.org/documentation/computers/processors.html)


### Related projects

- https://github.com/kholia/Colorlight-5A-75B
- https://github.com/kholia/xvc-esp32
- https://github.com/kholia/xvc-esp8266


### Licensing

Upstream: https://github.com/strongleg/xvcpi and https://github.com/derekmulcahy/xvcpi projects.

This work, "xvcpi.c", is a derivative of "xvcServer.c" (https://github.com/Xilinx/XilinxVirtualCable)

"xvcServer.c" is licensed under CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)
by Avnet and is used by Xilinx for XAPP1251.

"xvcServer.c", is a derivative of "xvcd.c" (https://github.com/tmbinc/xvcd)
by tmbinc, used under CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/).

Portions of "xvcpi.c" are derived from OpenOCD (http://openocd.org)

"xvcpi.c" is licensed under CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)
by Derek Mulcahy.

The [XVC 1.0 protocol description](docs/xvc-protocol.md) is Copyright 2015-2017 Xilinx, Inc., licensed under the Apache License, Version 2.0.
