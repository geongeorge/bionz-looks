# Check your camera

This asks your camera what it is and tells you whether bionz-looks can work on it. It installs nothing and changes
nothing. See [the list](SUPPORTED_CAMERAS.md) first: your camera may already have an answer.

> **Do not run `deploy_hud.py` on anything but an RX100 II.** This is unofficial software, at your own risk.

**Before you start:** charge the battery, set `MENU → Setup → USB Connection` to `Mass Storage`, turn the camera on and
plug it in with a cable that carries data. Close Photos and any other app using the camera.

## With Claude Code

Open Claude Code in an empty folder and paste this. It has to be Claude Code on the computer the camera is plugged
into; the claude.ai website cannot reach USB.

```text
Help me check whether my Sony camera can run bionz-looks. I may not be technical, so explain each step simply.

1. Clone https://github.com/geongeorge/bionz-looks and https://github.com/ma1co/Sony-PMCA-RE next to each other here.
   Read bionz-looks/docs/SUPPORTED_CAMERAS.md, bionz-looks/docs/TEST_YOUR_CAMERA.md and
   bionz-looks/tools/check_camera.py before running anything.
2. Ask which camera I have. If the list already answers it, tell me and ask whether I still want to run the check.
3. Create .pmca-venv here, install Sony-PMCA-RE/requirements.txt without pyinstaller, and install libusb if it is
   missing (ask me first).
4. Ask me to connect the camera in Mass Storage mode. Run check_camera.py without --deep. On Mac or Linux it needs
   sudo: give me the command to run in my own terminal, and never ask for my password in the chat.
5. Show me the answer. Only if the camera is a DSC-RX100, RX100M2, RX100M3, RX100M4 or RX100M5, offer --deep. Explain that it only reads,
   but switches the camera to Sony's service mode until I restart it. Wait for my yes.
6. Read camera-report.txt with me and help me file it at
   https://github.com/geongeorge/bionz-looks/issues/new?template=camera-report.yml
   Show me the text first. I will post it myself.

Rules:
- Only check. Do not run deploy_hud.py, safe_update.py, "bringup.py push", "bringup.py run-cmd", or any Sony-PMCA-RE
  command that writes, updates or tweaks.
- Do not write to the camera, scan its memory, or edit the scripts to get past a model check or an error.
- If a step fails twice, stop, and put the exact error in the report.
- Say what you know and what you are guessing. "Functions found" does not mean the looks work.
```

## Without Claude

Needs Python 3 and Git. On a Mac: `brew install libusb`. On Ubuntu/Debian: `sudo apt install libusb-1.0-0 python3-venv`.

```bash
git clone https://github.com/geongeorge/bionz-looks.git
git clone https://github.com/ma1co/Sony-PMCA-RE.git
python3 -m venv .pmca-venv
grep -v pyinstaller Sony-PMCA-RE/requirements.txt > requirements.txt
.pmca-venv/bin/pip install -r requirements.txt
sudo .pmca-venv/bin/python bionz-looks/tools/check_camera.py
```

On Windows, in PowerShell, the last four lines are:

```powershell
py -m venv .pmca-venv
Get-Content Sony-PMCA-RE\requirements.txt | Where-Object { $_ -notmatch 'pyinstaller' } | Set-Content -Encoding ascii requirements.txt
.pmca-venv\Scripts\pip install -r requirements.txt
.pmca-venv\Scripts\python bionz-looks\tools\check_camera.py
```

### The deeper check: RX100, RX100 III, RX100 IV and RX100 V

Update the camera to Sony's last firmware first (1.10 for the original RX100, [also without Windows](UPDATE_FIRMWARE.md);
2.00 for the III, IV and V), then add
`--deep` to the last command. It reads a few small pieces of
memory and the camera's boot settings. Afterwards unplug USB, turn the camera off, take the battery out for 10 seconds
and start it again. You may need to set the date. Use a Mac or Linux: Windows needs extra USB drivers for this part.

## Send the result

Paste `camera-report.txt` into a
[camera report](https://github.com/geongeorge/bionz-looks/issues/new?template=camera-report.yml). "It did not work" is
useful too. The file has no serial number in it.
