# Goodix GT827 Linux touchscreen driver

This repository documents a working Linux touchscreen driver for the Goodix
GT827 controller used in an Allwinner A10 Piranha tablet.

The driver was ported to the Linux 7.2 kernel API by studying the Android
vendor module `gt811_ts-827-fz.ko`. GT827 uses a different protocol from the
Goodix GT9xx family, so the standard `goodix.c` driver is not suitable.

## Status

- I²C address: `0x5d`
- Single-touch and multi-touch support
- Linux MT-B input protocol
- Panel resolution: 800×480
- Panel configuration: selected automatically through register `0x0ff5`
- Verified hardware: Piranha Business II Tab / Allwinner A10

This is a useful starting point for other GT827 devices, but it is not a
universal plug-and-play driver. GPIO assignments, configuration data and
coordinate calibration may differ between panels.

## Source files

The self-contained driver source is included in this directory:

```text
drivers/gt827/gt827.c
drivers/gt827/gt827_cfg.h
```

The original kernel-tree copies are kept at:

```text
kernel/linux/drivers/input/touchscreen/gt827.c
kernel/linux/drivers/input/touchscreen/gt827_cfg.h
```

The board-specific Device Tree example is:

```text
dts/sun4i-a10-piranha.dts
```

Example panel configuration files are stored under `gt811/android-ko/`.
They were extracted from a device-specific Android vendor module and should
only be redistributed after checking their licensing and compatibility.

## Building

```bash
source scripts/00-env.sh
cd kernel/linux
make ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
  M=drivers/input/touchscreen modules -j"$(nproc)"
```

The resulting module is:

```text
kernel/linux/drivers/input/touchscreen/gt827.ko
```

## Testing on the tablet

```bash
scp kernel/linux/drivers/input/touchscreen/gt827.ko \
  piranha@TABLET_IP:/tmp/gt827.ko
```

Install the three panel configuration files as firmware:

```sh
sudo install -m 644 cfg_A.bin /lib/firmware/gt827-cfg-A.bin
sudo install -m 644 cfg_B.bin /lib/firmware/gt827-cfg-B.bin
sudo install -m 644 cfg_C.bin /lib/firmware/gt827-cfg-C.bin
```

Load and test the module:

```sh
sudo modprobe -r gt827 2>/dev/null || true
sudo dmesg -C
sudo insmod /tmp/gt827.ko
sudo evtest /dev/input/event5
```

A successful probe should show messages similar to:

```text
GT827 chip id: 0x27
panel register 0x0ff5=0x00, gt827-cfg-B.bin selected
GT827 ready: 800x480
```

## Device Tree requirements

```dts
touchscreen@5d {
    compatible = "goodix,gt827";
    reg = <0x5d>;
    interrupt-parent = <&pio>;
    interrupts = <7 21 IRQ_TYPE_EDGE_FALLING>;
    reset-gpios = <&pio 1 13 GPIO_ACTIVE_HIGH>;
    touchscreen-size-x = <800>;
    touchscreen-size-y = <480>;
};
```

The GPIO numbers above are specific to the Piranha A10 board and must be
adapted for other hardware.

## Coordinate calibration

The verified Piranha panel uses an approximate raw vertical range of
`80..600`, mapped to the 0..480 screen range. For another panel, adjust these
constants in `gt827.c` if the touchscreen has an offset, dead area or reversed
direction:

```c
GT827_RAW_Y_MIN
GT827_RAW_Y_MAX
```

## Known limitations

- This driver has not yet been submitted upstream.
- GT827 panels depend heavily on their configuration data.
- On some minimal Alpine root filesystems, `depmod -a` may hang; direct
  `insmod` can be used for testing.
- Android vendor configuration blobs may have separate copyright and license
  terms and should not automatically be treated as GPL-licensed.

## License

The new Linux driver code is released under GPL-2.0. Vendor firmware and
configuration data may be subject to separate licensing terms.
