# Test version for the original RX100

**Experimental.** For the first RX100 (DSC-RX100) on firmware 1.10 only. It was built from Sony's firmware and passes
our tests in an emulator, but **nobody has run it on a real RX100 yet**. If you try it, you are the first.

- Nothing starts by itself, and no Sony setting is changed. Taking the battery out for 10 seconds ends everything.
- It copies a few small files to the camera's internal storage. `remove` deletes them.
- It stops before copying anything if your camera's memory does not match what we expect.
- It is unofficial software, at your own risk. Do not run `deploy_hud.py`; that one is for the RX100 II.

## Before you start

1. Check `MENU → Setup → Version`. If it is not 1.10, [update first](UPDATE_FIRMWARE.md).
2. Do [the check](TEST_YOUR_CAMERA.md) with `--deep` first. Continue only if it says `all functions found`.
3. Use a Mac or Linux computer. Install [Zig](https://ziglang.org/download/), then run `make rx100` in `bionz-looks`.
4. Charge the battery. Set mode `P`, Creative Style `Standard` (all at 0), DRO/Auto HDR `Off`, Picture Effect `Off`,
   Quality `Fine`, USB Connection `Mass Storage`, and a long Power Save time.

Run every step from the folder that holds `bionz-looks` and `.pmca-venv`:

```bash
sudo .pmca-venv/bin/python bionz-looks/tools/rx100_test.py record
```

## The steps

| Step | What to do | What should happen |
| :--- | :--- | :--- |
| 1. `record` | Unplug, go to the shooting screen, point at something with normal light. After 45 seconds, for a minute: press `?`, press the wheel up, down, left, right and center, turn the lens ring both ways | Nothing visible. It only reads |
| `results` | Plug in again after 2 minutes | It says the camera's colors were saved |
| 2. `try` | Unplug, go to the shooting screen, take a JPEG while the picture is black and white | Black and white after 45 seconds, normal again a minute later |
| `results` | Plug in again | The log ends with `exit code 0` |
| 3. `menu` | Unplug, go to the shooting screen, hold `?` | The film look menu. Battery out to stop |
| `remove` | When you are done | Our files are gone |

Step 2 uses the colors from step 1, because every look is built on top of the camera's own. Step 3 refuses to start
until step 1 has found your camera's screen and buttons.

**If anything looks wrong,** take the battery out for 10 seconds.

## Send the result

After each `results`, post `rx100-report.txt` in a
[camera report](https://github.com/geongeorge/bionz-looks/issues/new?template=camera-report.yml), with the photo from
step 2 if you have it. A failure is just as useful.
