#!/usr/bin/env python3
import argparse
import os
import sys
import time

try:
    from j2534 import Error_ID, J2534, Protocol_ID
except ImportError:
    print("Missing dependency: j2534 module not found.", file=sys.stderr)
    print("Install with: pip install kwp2000-can", file=sys.stderr)
    raise SystemExit(2)


def parse_hex_data(data_text: str) -> bytes:
    data_text = data_text.replace(" ", "").replace(":", "")
    if len(data_text) % 2 != 0:
        raise ValueError("Data hex length must be even, e.g. 112233")
    return bytes.fromhex(data_text)


def err_name(err_obj) -> str:
    if err_obj is None:
        return "None"
    return getattr(err_obj, "name", str(err_obj))


def is_ok(err_obj) -> bool:
    return err_obj in (Error_ID.ERR_SUCCESS, Error_ID.STATUS_NOERROR)


def get_last_error_text(interface: J2534) -> str:
    try:
        msg = interface.PassThruGetLastError()
        return msg.value.decode("ascii", errors="replace")
    except Exception as exc:
        return f"<PassThruGetLastError failed: {exc}>"


def check_ok(interface: J2534, err_obj, where: str):
    if not is_ok(err_obj):
        raise RuntimeError(
            f"{where} failed: {err_name(err_obj)}; "
            f"dll says: {get_last_error_text(interface)}"
        )


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Smoke test for J2534 SLCAN DLL via j2534-api wrapper"
    )
    parser.add_argument(
        "--dll",
        default="j2534_slcan_x64.dll",
        help="Path to J2534 DLL (default: j2534_slcan_x64.dll)",
    )
    parser.add_argument(
        "--protocol",
        choices=["can", "iso15765"],
        default="can",
        help="J2534 protocol to connect with",
    )
    parser.add_argument(
        "--baud",
        type=int,
        default=500000,
        help="CAN baud rate passed to PassThruConnect",
    )
    parser.add_argument(
        "--read-timeout-ms",
        type=int,
        default=500,
        help="Timeout for each PassThruReadMsgs call",
    )
    parser.add_argument(
        "--listen-seconds",
        type=float,
        default=3.0,
        help="How long to listen for RX messages after connect",
    )
    parser.add_argument(
        "--send-id",
        type=lambda x: int(x, 0),
        default=0x7DF,
        help="CAN ID to send (default: 0x7DF)",
    )
    parser.add_argument(
        "--send-data",
        default="02010C,02010D",
        help="Comma-separated CAN payload hex frames (e.g. 02010C,02010D)",
    )
    parser.add_argument(
        "--tx-repeat",
        type=int,
        default=1,
        help="How many times to repeat each send payload",
    )
    parser.add_argument(
        "--tx-interval-ms",
        type=int,
        default=100,
        help="Delay between transmitted frames in milliseconds",
    )
    parser.add_argument(
        "--skip-tx",
        action="store_true",
        help="Skip transmit phase and only listen",
    )

    args = parser.parse_args()
    dll_path = os.path.abspath(args.dll)
    protocol = Protocol_ID.CAN if args.protocol == "can" else Protocol_ID.ISO15765

    if not os.path.isfile(dll_path):
        print(f"DLL not found: {dll_path}", file=sys.stderr)
        return 2

    interface = None
    device_id = None
    channel_id = None
    opened = False
    connected = False

    try:
        interface = J2534(windll=dll_path)
        err, device_id = interface.PassThruOpen()
        check_ok(interface, err, "PassThruOpen")
        opened = True
        print(f"PassThruOpen: OK, DeviceID={int(device_id.value)}")

        err, fw, dllv, apiv = interface.PassThruReadVersion(device_id)
        check_ok(interface, err, "PassThruReadVersion")
        print(
            "Version: "
            f"Firmware='{fw.value.decode(errors='replace')}', "
            f"DLL='{dllv.value.decode(errors='replace')}', "
            f"API='{apiv.value.decode(errors='replace')}'"
        )

        err, channel_id = interface.PassThruConnect(
            device_id,
            protocol.value,
            args.baud,
        )
        check_ok(interface, err, "PassThruConnect")
        connected = True
        print(
            f"PassThruConnect: OK, ChannelID={int(channel_id.value)}, "
            f"Protocol={args.protocol}, Baud={args.baud}"
        )

        if not args.skip_tx:
            payload_specs = [token.strip() for token in args.send_data.split(",") if token.strip()]
            if len(payload_specs) == 0:
                payload_specs = ["02010C"]

            if args.tx_repeat < 1:
                raise ValueError("--tx-repeat must be >= 1")
            if args.send_id > 0x1FFFFFFF:
                raise ValueError("CAN ID must be <= 0x1FFFFFFF")

            tx_sent = 0
            for _ in range(args.tx_repeat):
                for payload_text in payload_specs:
                    payload = parse_hex_data(payload_text)
                    if len(payload) > 8:
                        raise ValueError("Only classic CAN payload up to 8 bytes is supported")

                    wire = args.send_id.to_bytes(4, "big") + payload
                    err = interface.PassThruWriteMsgs(
                        channel_id,
                        wire,
                        protocol.value,
                        pNumMsgs=1,
                        Timeout=1000,
                    )
                    check_ok(interface, err, "PassThruWriteMsgs")
                    tx_sent += 1
                    print(
                        f"TX[{tx_sent}]: id=0x{args.send_id:X} "
                        f"data={payload.hex().upper()}"
                    )

                    time.sleep(args.tx_interval_ms / 1000.0)

            print(f"Transmit phase complete. Sent {tx_sent} frame(s).")
        else:
            print("Transmit phase skipped by --skip-tx.")

        deadline = time.time() + args.listen_seconds
        got_msgs = 0
        while time.time() < deadline:
            err, data, _num = interface.PassThruReadMsgs(
                channel_id,
                protocol.value,
                pNumMsgs=1,
                Timeout=args.read_timeout_ms,
            )

            if not is_ok(err) and err.name != "ERR_TIMEOUT":
                raise RuntimeError(
                    f"PassThruReadMsgs failed: {err_name(err)}; "
                    f"dll says: {get_last_error_text(interface)}"
                )
            if data is None:
                continue

            if len(data) < 4:
                continue

            can_id = int.from_bytes(data[0:4], "big")
            payload = bytes(data[4:])
            is_ext = can_id > 0x7FF
            print(
                f"RX: id=0x{can_id:X} {'EXT' if is_ext else 'STD'} "
                f"len={len(payload)} data={payload.hex().upper()}"
            )
            got_msgs += 1

        print(f"Listen done. Received {got_msgs} frame(s).")
        return 0

    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    finally:
        if interface is not None and connected and channel_id is not None:
            try:
                err = interface.PassThruDisconnect(channel_id)
                if is_ok(err):
                    print("PassThruDisconnect: OK")
                else:
                    print(
                        f"PassThruDisconnect failed: {err_name(err)}; "
                        f"dll says: {get_last_error_text(interface)}",
                        file=sys.stderr,
                    )
            except Exception as exc:
                print(f"PassThruDisconnect exception: {exc}", file=sys.stderr)

        if interface is not None and opened and device_id is not None:
            try:
                err = interface.PassThruClose(device_id)
                if is_ok(err):
                    print("PassThruClose: OK")
                else:
                    print(
                        f"PassThruClose failed: {err_name(err)}; "
                        f"dll says: {get_last_error_text(interface)}",
                        file=sys.stderr,
                    )
            except Exception as exc:
                print(f"PassThruClose exception: {exc}", file=sys.stderr)


if __name__ == "__main__":
    raise SystemExit(main())
