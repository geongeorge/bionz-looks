# Supported cameras

**Only the RX100 II on firmware 1.10 is supported.** The installer refuses every other model.

## RX100 series

| Camera | Model | Chip | bionz-looks | What you can do |
| :--- | :--- | :--- | :--- | :--- |
| RX100 | DSC-RX100 | CXD4132 | Experimental test version | [Run the check](TEST_YOUR_CAMERA.md) with `--deep`, then [the test](RX100_TEST.md) |
| **RX100 II** | DSC-RX100M2 | CXD4132 | **Works** | [Install](../README.md) |
| RX100 III | DSC-RX100M3 | CXD90014 | Not yet, possible | [Run the check](TEST_YOUR_CAMERA.md) with `--deep` and send the report |
| RX100 IV | DSC-RX100M4 | CXD90014 | Not yet, possible | [Run the check](TEST_YOUR_CAMERA.md) with `--deep` and send the report |
| RX100 V | DSC-RX100M5 | CXD90014 | Not yet, possible | [Run the check](TEST_YOUR_CAMERA.md) with `--deep` and send the report |
| RX100 VA | DSC-RX100M5A | CXD90045 | No | Nothing ready to install: Sony-signed software only |
| RX100 VI | DSC-RX100M6 | not checked | No | Nothing ready to install: Sony-signed software only |
| RX100 VII | DSC-RX100M7 | not checked | No | Research only, at [prism-research](https://github.com/AlphaPrism-dev/prism-research) |

### Why the III, IV and V look possible

Their chip is newer, but the image processor is laid out the same way: a 96-point tone table at `+0x15300`, nine
numbers at `+0x15494` that set where those points sit, and a 3x3 color table at `+0x1550c`. Only the base address
differs (`0xF3200000` instead of `0xF4000000`). Sony's 2.00 firmware for all three has the functions that write them.
Nobody has run our looks on one yet. Still needed:

- **A report from a real camera** that confirms the addresses.
- **That camera's standard tone curve and colors,** read while it runs. Our looks are built on the RX100 II's.
- **A build of the on-camera program for that chip,** with its own addresses for the screen and buttons.

Until then, owners report that [Recipe Lab](https://github.com/voxivoid/recipe-lab-sony-pmca) works on these three. It
is a separate app that uses Sony's own settings for its film looks, so the results differ from the looks here.

Sources for this part: Sony's firmware,
[prism-research](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/a6000/ISP_REGISTER_MAP.md) (MIT) for the
register map, and Recipe Lab's published function addresses, checked against Sony's files. No Recipe Lab code is used:
it is GPL-3.0 and this project is MIT.

## What was checked, and how

Sony's official updaters were unpacked and searched for the four functions bionz-looks replaces
(`tools/scan_firmware.py`). This shows what is in the firmware. It does **not** show that looks work on that camera.

| Camera, firmware | Tone curve | Photo color | Live view color | 3D LUT |
| :--- | :--- | :--- | :--- | :--- |
| RX100 II 1.10 | `0x344f94` | `0x1385f4` | `0x137388` | `0x61df8` |
| RX100 1.10 | `0x35fd60` | `0x277d1c` | `0x276ab4` | different code |
| A99 1.02 | `0x37a104` | `0x2836a4` | `0x282430` | `0xc0590` |
| A58 1.01 | `0x341484` | `0x1321c4` | `0x130f58` | `0x64548` |
| NEX-6 1.03 | `0x383e8c` | `0x28f1e4` | `0x28df7c` | `0xc33d8` |
| NEX-5R 1.03 | `0x3879b4` | `0x292ce4` | `0x291a78` | `0xc5090` |
| NEX-5T 1.01 | `0x388e4c` | `0x29391c` | `0x2926b0` | `0xc5620` |
| QX100 3.00 | `0x34037c` | `0x1376f4` | `0x13648c` | `0x61ac8` |
| QX10 3.00 | `0x33bf2c` | `0x134e14` | `0x133ba8` | `0x607b0` |
| NEX-5N, NEX-7, NEX-F3, A37, A57, A65, A77, HX20V | different code | found | different code | different code |
| RX100 III 2.00 | `0x5eb422` * | `0x5eb5ee` * | not checked | not checked |
| RX100 IV 2.00 | `0x6b4032` * | `0x6b41fe` * | not checked | not checked |
| RX100 V 2.00 | `0x748b76` * | `0x70e7b6` * | not checked | not checked |

\* Different code for a different chip. Addresses found by Recipe Lab, checked here against Sony's files.
`scan_firmware.py` does not look for these.

The RX100 VA, VI and VII were not scanned. Their signing status comes from
[Recipe Lab's notes](https://github.com/voxivoid/recipe-lab-sony-pmca/blob/main/docs/FAQ.md) and the
[Sony-PMCA-RE](https://github.com/ma1co/Sony-PMCA-RE) documentation.

## The original RX100

There is a [test version](RX100_TEST.md). In Sony's 1.10 firmware the tone and color functions write to the same chip
registers as on the RX100 II, and the button codes and button memory layout are the same too. Our program passes its
tests against that firmware in an emulator. Still unknown until someone tries it on a real camera:

1. Whether the camera's memory is laid out at run time the way its firmware says.
2. Where its screen memory is. The program looks it up, and does not draw if it cannot find it.
3. How the looks turn out. They are rebuilt on each camera's own standard colors.

Auto-start and the normal installer stay off for this model until that is confirmed.

## Repeating the scan

```bash
curl -O https://di.update.sony.net/IMT/Update_DSCRX100V110.exe
# Carve out the firmware (it starts at the bytes 89 55 46 55), then unpack it with ma1co/fwtool.py
python3 tools/scan_firmware.py path/to/av-cam.bin
```
