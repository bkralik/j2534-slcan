# J2534 SLCAN Proxy DLL

This project implements a Windows J2534-1 (04.04) DLL that proxies classic CAN and ISO 15765-2 (ISO-TP) traffic to a Lawicel-compatible SLCAN adapter on a serial COM port.

## Highlights

- Native x86 and x64 DLL builds for 32-bit and 64-bit diagnostic applications.
- Raw 11-bit and 29-bit classic CAN communication.
- ISO-TP single-frame and multi-frame segmentation/reassembly for J2534 `ISO15765` channels.
- J2534 pass, block, and flow-control message filters.
- Background periodic messages, including UDS Tester Present keep-alives.
- Protection against lost CAN frames when an adapter response and received frame are interleaved on the serial link.
- One delayed retry when a quiet vehicle bus rejects the first wake-up transmission.
- Configurable file logging from errors through complete J2534 message traces.

## Changes in this version

The original implementation treated both `CAN` and `ISO15765` messages as raw CAN frames. This version adds the transport behavior expected by production J2534 diagnostic applications:

- `ISO15765` messages are now converted between the J2534 representation and ISO-TP wire frames.
- Multi-frame responses are reassembled before being returned to the application.
- Multi-frame requests are segmented after the ECU supplies flow control.
- `FLOW_CONTROL_FILTER` definitions are retained and used to select the response CAN ID and the CAN ID used for generated flow-control frames.
- `ISO15765_BS`, `ISO15765_STMIN`, and `ISO15765_FRAME_PAD` are honored.
- `PassThruStartPeriodicMsg` and `PassThruStopPeriodicMsg` are implemented with a shared background worker.
- Incoming SLCAN frames observed while waiting for a transmit acknowledgement are queued instead of discarded.
- A SLCAN `BEL` rejection on the first transmission is retried once after 50 ms, which handles adapters that reject the initial wake-up frame on a quiet vehicle network.
- `CLEAR_RX_BUFFER` now clears both the operating-system serial buffer and the DLL's interleaved-frame queue.

## Architecture: 32-bit or 64-bit?

Use the DLL bitness that matches the host application process:

- 32-bit J2534 app -> **32-bit DLL**
- 64-bit J2534 app -> **64-bit DLL**

On 64-bit Windows 10, many existing automotive tools are still 32-bit, so in practice the 32-bit DLL is often required. If you do not know what your host tool is, build both and use the one matching the tool executable architecture.

## Config File

The DLL reads `j2534_slcan.ini` from the same directory as the DLL:

```ini
[slcan]
ComPort=COM5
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

`ComPort=COM5` is the configuration used for the validated adapter. Change it to the port assigned to the adapter on another PC.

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

| Function | Status | Notes |
| --- | --- | --- |
| `PassThruOpen` / `PassThruClose` | Implemented | Opens the configured serial adapter. |
| `PassThruConnect` / `PassThruDisconnect` | Implemented | Supports `CAN` and `ISO15765`; one active channel. |
| `PassThruReadMsgs` / `PassThruWriteMsgs` | Implemented | Raw CAN or ISO-TP according to the connected protocol. |
| `PassThruStartPeriodicMsg` / `PassThruStopPeriodicMsg` | Implemented | Up to 16 concurrent periodic messages through one worker thread. |
| `PassThruStartMsgFilter` / `PassThruStopMsgFilter` | Implemented | Pass, block, and ISO-TP flow-control filters; up to 128 filters. |
| `PassThruReadVersion` / `PassThruGetLastError` | Implemented | Reports J2534 API version `04.04`. |
| `PassThruIoctl` | Partially implemented | See the supported ioctls below. |
| `PassThruSetProgrammingVoltage` | Not supported | The SLCAN adapter has no programming-voltage control. |

Supported ioctls and configuration parameters:

- `GET_CONFIG`: `DATA_RATE`.
- `SET_CONFIG`: `DATA_RATE`, `ISO15765_BS`, and `ISO15765_STMIN`. Unknown parameters are logged and ignored so applications can continue.
- `CLEAR_RX_BUFFER`: clears the Windows serial RX buffer and the DLL's internal queued frames.
- `CLEAR_TX_BUFFER`: clears the Windows serial TX buffer.
- `READ_VBATT`: returns a compatibility value of 12,000 mV; it is not a physical voltage measurement.

## CAN and ISO-TP behavior

### Raw CAN

For a `CAN` channel, `PASSTHRU_MSG.Data` contains a four-byte, big-endian CAN ID followed by zero to eight CAN data bytes. `CAN_29BIT_ID` or an ID above `0x7FF` selects an extended frame.

### ISO 15765-2

For an `ISO15765` channel, the application supplies:

```text
[4-byte big-endian CAN ID] [diagnostic payload without ISO-TP PCI bytes]
```

The DLL adds and removes ISO-TP protocol-control information automatically:

- Payloads up to seven bytes use a Single Frame.
- Payloads from 8 through 4095 bytes use First Frame / Consecutive Frame segmentation.
- `ISO15765_FRAME_PAD` pads transmitted CAN frames to eight bytes with zeroes.
- Multi-frame transmission waits for an ECU Flow Control frame and observes its block size and separation time.
- Multi-frame reception uses the matching J2534 flow-control filter to transmit Flow Control CTS, then returns one reassembled J2534 message.
- Configured receive filters are applied before frames are exposed to the application.
- Millisecond STmin values are observed directly. ISO-TP sub-millisecond STmin values are conservatively rounded to a 1 ms Windows sleep.

A typical flow-control filter uses an all-ones four-byte mask, the ECU response ID as the pattern, and the tester request ID as the flow-control message. Diagnostic applications such as HMA create these filters automatically.

## Reliability and performance optimizations

SLCAN uses the same serial stream for command acknowledgements and received CAN frames. A fast ECU can respond before the adapter sends the empty `CR` acknowledgement for the preceding transmit command. The DLL therefore keeps a bounded queue of complete SLCAN receive lines encountered while waiting for an acknowledgement. `PassThruReadMsgs` drains this queue before blocking on the serial port, preventing fast diagnostic responses from being lost.

Additional implementation details:

- Serial access, channel state, filters, and transport state are protected by one critical section.
- Timeout calculations use a single monotonic deadline so retries and multi-frame transfers do not restart the caller's timeout.
- Filters, queued SLCAN lines, and periodic-message slots use bounded static storage; no allocation is performed in the normal read/write path.
- All periodic messages share one worker thread rather than creating one thread per message.
- The periodic worker sleeps until the next due message or a configuration wake event.
- Shutdown signals and joins the periodic worker before closing the serial channel.

## Current limitations

- Classic CAN only; CAN FD is not supported.
- One physical device and one active J2534 channel per DLL instance.
- ISO-TP normal addressing is implemented; extended/mixed addressing is not implemented.
- ISO-TP payloads are limited to the classic 12-bit length field (4095 bytes).
- The SLCAN adapter must support the standard `t`/`T` ASCII frame format and empty-`CR` command acknowledgements.

## Verified compatibility

The x86 DLL was validated end-to-end with HMA J2534 Diagnostics and a 2023 Hyundai IONIQ 6 RWD (160 kW) at 500 kbit/s through the adapter on `COM5`:

- HMA Auto VIN successfully received and reassembled the 17-character VIN response.
- HMA identified the vehicle as `IONIQ 6 (CE EV) / 2023 / 160 kW`.
- A BMS diagnostic session was opened through request ID `0x7E4` and response ID `0x7EC`.
- HMA displayed BMS part number, software version, manufacturing date, supplier, and serial-number information.
- Multi-frame ECU information responses and generated flow-control frames were observed in the J2534 debug log.
- A 3000 ms periodic Tester Present message continued transmitting after the ECU-information page loaded.

The x64 DLL was also smoke-tested directly over J2534 with an ISO-TP Tester Present request and a positive ECU response.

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

ISO-TP Tester Present smoke test (do not include the ISO-TP length/PCI byte in `--send-data`):

```bat
python test_j2534.py --dll .\j2534_slcan_x64.dll --protocol iso15765 --baud 500000 --send-id 0x7E2 --send-data 3E00 --listen-seconds 3
```

Important:
- Python bitness must match DLL bitness (64-bit Python for `*_x64.dll`, 32-bit Python for `*_x86.dll`).
- Ensure `j2534_slcan.ini` is next to the DLL and points to the correct COM port.
- The bundled Python smoke test does not install an ECU-specific flow-control filter, so use a diagnostic application or a dedicated test harness when testing multi-frame ISO-TP responses.
