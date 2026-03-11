# J2534 SLCAN Proxy DLL

This project implements a Windows J2534 DLL that proxies CAN traffic to an SLCAN adapter on a serial COM port.

## Architecture: 32-bit or 64-bit?

Use the DLL bitness that matches the host application process:

- 32-bit J2534 app -> **32-bit DLL**
- 64-bit J2534 app -> **64-bit DLL**

On 64-bit Windows 10, many existing automotive tools are still 32-bit, so in practice the 32-bit DLL is often required. If you do not know what your host tool is, build both and use the one matching the tool executable architecture.

## Config File

The DLL reads `j2534_slcan.ini` from the same directory as the DLL:

```ini
[slcan]
ComPort=COM3
SerialBaud=115200
CanBaud=500000
LogLevel=3
LogFile=j2534_slcan.log
```

- `ComPort`: COM device (for example `COM3`, `COM12`, or full path `\\.\COM12`)
- `SerialBaud`: serial/UART speed to the adapter
- `CanBaud`: default CAN speed used if `PassThruConnect` is called with `BaudRate=0`
- `LogLevel`: logging verbosity (0=off,1=error,2=warn,3=info,4=debug)
- `LogFile`: path to log output file (absolute or relative to DLL directory)

### Log levels

- `0` (`OFF`) - no logging
- `1` (`ERROR`) - only failing calls and error returns
- `2` (`WARN`) - reserved for important abnormal conditions while continuing
- `3` (`INFO`) - method entry/exit and major operations (default)
- `4` (`DEBUG`) - verbose traces, including low-level returns and extra diagnostics

## Build

### MSVC (Build Tools)

```bat
build.bat            :: builds both x86 and x64
build.bat x86        :: build only x86
build.bat x64        :: build only x64
build.bat install    :: build both and install to Program Files directories
build.bat install x86 :: build x86 and install to Program Files (x86)\j2534-slcan
build.bat install x64 :: build x64 and install to Program Files\j2534-slcan
```

`build.bat install*` must be run as Administrator to write into `Program Files`.

### Install for J2534 clients (Windows registry)

1. Copy DLLs into install folders:
   - `C:\Program Files\j2534-slcan\j2534_slcan_x64.dll`
   - `C:\Program Files (x86)\j2534-slcan\j2534_slcan_x86.dll`
2. Copy `j2534_slcan.ini` into each DLL folder.
3. Edit paths in `install_j2534.reg` if installed in a different location.
4. Run command prompt as Administrator:

```bat
reg import install_j2534.reg
```

This registers both x64 and x86 entries under:
- `HKLM\SOFTWARE\PassThruSupport.04.04` (64-bit apps)
- `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04` (32-bit apps)

## Supported J2534 functions

- Implemented: open/close/connect/disconnect/read/write/read-version/get-last-error/ioctl(filter stubs)
- Not supported: periodic messages, programming voltage

Notes:
- Classic CAN payload up to 8 bytes is supported.
- Protocol IDs supported: `CAN` and `ISO15765` (both forwarded as raw CAN over SLCAN).

## J2534 specification reference

J2534 API definitions reference:
[Comer352L/FreeSSM J2534.h](https://github.com/Comer352L/FreeSSM/blob/master/src/J2534.h)

SLCAN protocol reference:
[WeActStudio USB2CANFDV1](https://github.com/WeActStudio/WeActStudio.USB2CANFDV1)

## Python test

`test_j2534.py` now uses the pip-provided `j2534` wrapper API.

Install dependency:

```bat
python -m pip install kwp2000-can
```

Then run:

```bat
python test_j2534.py --dll .\j2534_slcan_x64.dll --protocol can --baud 500000 --listen-seconds 5
```

Optional TX test:

```bat
python test_j2534.py --dll .\j2534_slcan_x64.dll --send-id 0x7DF --send-data 02010C --listen-seconds 5
```

Important:
- Python bitness must match DLL bitness (64-bit Python for `*_x64.dll`, 32-bit Python for `*_x86.dll`).
- Ensure `j2534_slcan.ini` is next to the DLL and points to the correct COM port.
