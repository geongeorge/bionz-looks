# Update to firmware 1.10 without Windows

For the original RX100 and the RX100 II. This installs Sony's own, unchanged firmware. Sony's Mac updater for these
cameras does not run on newer Macs, so this uses a small script instead.

**Check first:** `MENU → Setup → Version`. If it says `1.10`, you are done.

> **An interrupted update can leave a camera that does not start, and you cannot go back to the old version.** If you
> can borrow a Windows PC, Sony's own updater is the safer choice:
> [RX100](https://www.sony.com/electronics/support/downloads/W0010230),
> [RX100 II](https://www.sony.com/electronics/support/downloads/W0010232).

## Has this worked?

| Camera | Computer | Result |
| :--- | :--- | :--- |
| RX100 II | MacBook Pro, M4 Pro | Worked, 1.00 to 1.10. About 2 minutes of writing |
| RX100 | - | Not tried on a real camera yet |
| Either | Intel Mac, Linux | Not tried yet |

That one update stopped at 30% on the first try. The camera was on a USB hub, and the tool gave up after 5 seconds while
the camera can go quiet for 17. We plugged it straight into the Mac, raised the limit to 120 seconds, and it finished.
The script here has that longer limit built in. The script itself has only been tested against a simulated camera.

## 1. Set up the Mac

Needs [Homebrew](https://brew.sh). Skip this if you already did it for the camera check.

```bash
brew install libusb
git clone https://github.com/geongeorge/bionz-looks.git
git clone https://github.com/ma1co/Sony-PMCA-RE.git
python3 -m venv .pmca-venv
grep -v pyinstaller Sony-PMCA-RE/requirements.txt > requirements.txt
.pmca-venv/bin/pip install -r requirements.txt
```

## 2. Get the camera ready

1. Charge the battery fully.
2. Take the memory card out.
3. Set `MENU → Setup → USB Connection` to `Mass Storage`.
4. Plug the camera **straight into the Mac, not through a hub**, with a cable that carries data. Turn it on.
5. Close Photos, and keep the Mac plugged in and awake.

## 3. Update

Original RX100:

```bash
sudo .pmca-venv/bin/python bionz-looks/tools/update_firmware.py rx100
```

RX100 II:

```bash
sudo .pmca-venv/bin/python bionz-looks/tools/update_firmware.py rx100m2
```

It downloads the update from Sony, checks that the file is exactly Sony's, and checks your camera model. Then:

1. Type `UPDATE` when it asks.
2. If the camera asks to reset, choose yes. The screen then goes dark with a green light. That is normal.
3. **Do not touch the camera, cable or battery** until it says `Done`. It can pause for a while on the way.
4. The camera restarts. Check that `MENU → Setup → Version` says `1.10`, and set the date if it asks.

## If it stops

**Do not take the battery out.** Unplug only the USB cable, plug it straight into the Mac again, and run the same command.
The camera stays in update mode and the update starts over. This is what saved ours.

If it stops again, leave the camera as it is and
[tell us](https://github.com/geongeorge/bionz-looks/issues/new) the exact message.

| Message | What to do |
| :--- | :--- |
| `Access denied` | Put `sudo` in front of the command |
| `Found 0 Sony cameras` | Check the cable, `Mass Storage`, and that the camera is on |
| `Low battery` | Charge it fully first |
| `Memory card inserted` | Take the card out |
| `not in update mode yet` | Nothing was written. Choose yes on the camera, wait 10 seconds, run it again |
