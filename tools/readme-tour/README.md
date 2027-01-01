# The tour in the README

These scripts make `docs/images/readme/tour.gif`: one unbroken session on nd100x, drawn with the TDV 2200/9 S terminal
of [RetroTermWeb](https://github.com/RetroCoreLabs/RetroTermWeb), so that the charts of NOTIS-BG and the drawings of NOTIS-DRAW show as on the
real terminal. Nothing is filmed from a screen.

Needs Linux, Python 3 with Pillow, and the source code of RetroTermWeb.

```bash
R=path/to/RetroTermWeb/src/c
gcc -O2 -shared -fPIC -I$R/shared/terminal/include -I$R/shared/terminal \
    -o terminal_shim.so terminal_shim.c $R/shared/terminal/*.c

python3 record.py ../../build/bin/nd100x FOLDER tour.ev     # about five minutes
python3 render.py tour.ev tour.gif STILLS-FOLDER
```

`FOLDER` holds a copy of the machine, because the session writes to its disks:

| File | What it is |
|---|---|
| `m.ini` | `config/ND5000.ini` without the telnet lines, and with `fpp = 48` (this NOTIS-BG wants 48-bit floating point) |
| `ND5000.IMG`, `SCSI0.IMG`, `FLOPPY.IMG` | The disks it names |

On the ND-5000 disk these must be installed: PED and S3-CONFIG, one LED for the ND-5000, NOTIS-WP M07 in English, NOTIS-BG C04,
NOTIS-DRAW B, and the two files the editors open, `CHATTS:MODE` and `CHAT:PLNC`, under user SYSTEM.

To change the tour, edit `run()` in `record.py`.
