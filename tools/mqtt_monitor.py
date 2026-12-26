#!/usr/bin/env python3
"""
Arcana MQTT monitor: sensor frames as they arrive + encrypted command console.

Commands use one session (key exchange at start). Sensor frames are encrypted
with the comm key from registration, which this tool does not have: it shows
their arrival, not their content.

Usage: see tools/mqtt_crypto_test.py for the environment variables.
  python3 tools/mqtt_monitor.py
"""

import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arcana_session import COMMANDS, SessionError  # noqa: E402
from mqtt_crypto_test import (  # noqa: E402
    DeviceLink, add_broker_arguments, connect_broker, describe, load_device_key)


def main():
    parser = argparse.ArgumentParser(description="Arcana MQTT monitor (STM32F103)")
    add_broker_arguments(parser)
    args = parser.parse_args()

    link = DeviceLink(None, args.topic_prefix, args.timeout)

    def on_message(msg):
        if msg.topic == link.topic_rsp:
            link.on_response(msg.payload)
        elif msg.topic != link.topic_cmd:
            print(f"  [{time.strftime('%H:%M:%S')}] {msg.topic}: {len(msg.payload)} bytes")

    try:
        device_key = load_device_key()
        link.client = connect_broker(args.broker, args.port, "arcana_monitor",
                                     args.topic_prefix, on_message)
        link.connect(device_key)
    except SessionError as e:
        sys.exit(f"ERROR: {e}")

    print(f"Session established. Commands: {', '.join(COMMANDS)}, quit")
    try:
        for line in sys.stdin:
            name = line.strip().lower()
            if name in ("quit", "q"):
                break
            if name not in COMMANDS:
                if name:
                    print(f"  unknown command: {name}")
                continue
            try:
                print(f"  {name}: {describe(link.command(name))}")
            except SessionError as e:
                print(f"  {name}: {e}")
    except KeyboardInterrupt:
        pass
    link.client.loop_stop()
    link.client.disconnect()


if __name__ == "__main__":
    main()
