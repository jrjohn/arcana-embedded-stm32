#!/usr/bin/env python3
"""
MQTT command test: key exchange, then one encrypted command to the STM32F103.

Protocol: tools/arcana_session.py (ChaCha20 + HMAC-SHA256 after an ECDH P-256
key exchange). There is no plaintext mode: the device refuses commands outside
a session.

Usage:
  export ARCANA_PSK=<64 hex digits: the device key>
  export ARCANA_TOPIC_PREFIX=<prefix the device got at registration>
  python3 tools/mqtt_crypto_test.py                    # Ping (default)
  python3 tools/mqtt_crypto_test.py --cmd fw_version
"""

import argparse
import os
import queue
import ssl
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arcana_session import (  # noqa: E402
    COMMANDS, STATUS_NAMES, KeyExchange, SessionError, decode_response, encode_request)


def load_device_key():
    """ARCANA_PSK from the environment or tools/.env. Never hardcode it."""
    value = os.environ.get("ARCANA_PSK", "")
    env_file = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".env")
    if not value and os.path.exists(env_file):
        with open(env_file, encoding="utf-8") as f:
            for line in f:
                if line.startswith("ARCANA_PSK="):
                    value = line.strip().split("=", 1)[1].strip()
    if len(value) != 64:
        raise SessionError("set ARCANA_PSK (or tools/.env) to the 64 hex digits of the device key")
    return bytes.fromhex(value)


class DeviceLink:
    """Command and response topic of one device."""

    def __init__(self, client, prefix, timeout):
        self.client = client
        self.topic_cmd = f"{prefix}/cmd"
        self.topic_rsp = f"{prefix}/rsp"
        self.timeout = timeout
        self.responses = queue.Queue()
        self.session = None

    def on_response(self, payload):
        """The device publishes each response frame as hex text."""
        try:
            self.responses.put(bytes.fromhex(payload.decode("ascii")))
        except ValueError:
            print(f"[RX] ignored: not hex ({len(payload)} bytes)")

    def exchange(self, frame):
        while not self.responses.empty():
            self.responses.get_nowait()
        self.client.publish(self.topic_cmd, frame, qos=0)
        try:
            return self.responses.get(timeout=self.timeout)
        except queue.Empty:
            raise SessionError(f"no response on {self.topic_rsp} within {self.timeout} s") from None

    def connect(self, device_key):
        kex = KeyExchange(device_key)
        self.session = kex.accept(self.exchange(kex.request()))

    def command(self, name):
        cluster, command = COMMANDS[name]
        frame = self.session.seal(encode_request(cluster, command))
        return decode_response(self.session.open(self.exchange(frame)))


def describe(rsp):
    text = (f"cluster=0x{rsp['cluster']:02X} cmd=0x{rsp['command']:02X} "
            f"status={STATUS_NAMES.get(rsp['status'], rsp['status'])}")
    data = rsp["data"]
    if data:
        text += f" data={data.hex()}"
        if data.isascii() and data.decode("ascii").isprintable():
            text += f" \"{data.decode('ascii')}\""
    return text


def connect_broker(broker, port, client_id, prefix, on_message):
    import paho.mqtt.client as mqtt  # pip install paho-mqtt
    import threading

    subscribed = threading.Event()
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=client_id,
                         transport="websockets")
    client.username_pw_set(os.environ.get("MQTT_USER", "user"), os.environ.get("MQTT_PASS", "pass"))
    client.tls_set(cert_reqs=ssl.CERT_REQUIRED)
    client.ws_set_options(path="/mqtt")
    client.on_connect = lambda c, *_: c.subscribe(f"{prefix}/#")
    client.on_subscribe = lambda *_: subscribed.set()
    client.on_message = lambda _c, _u, msg: on_message(msg)
    client.connect(broker, port, 60)
    client.loop_start()
    if not subscribed.wait(10):
        raise SessionError("broker did not confirm the subscription")
    return client


def add_broker_arguments(parser):
    parser.add_argument("--broker", default=os.environ.get("MQTT_BROKER", "mqtt.example.com"))
    parser.add_argument("--port", type=int, default=int(os.environ.get("MQTT_PORT", "443")))
    parser.add_argument("--topic-prefix", default=os.environ.get("ARCANA_TOPIC_PREFIX", "/arcana"))
    parser.add_argument("--timeout", type=int, default=15, help="response timeout in seconds")


def main():
    parser = argparse.ArgumentParser(description="Encrypted MQTT command test (STM32F103)")
    parser.add_argument("--cmd", default="ping", choices=sorted(COMMANDS))
    add_broker_arguments(parser)
    args = parser.parse_args()

    client = None
    try:
        device_key = load_device_key()
        link = DeviceLink(None, args.topic_prefix, args.timeout)

        def on_message(msg):
            if msg.topic == link.topic_rsp:
                link.on_response(msg.payload)

        client = connect_broker(args.broker, args.port, "arcana_crypto_test",
                                args.topic_prefix, on_message)
        link.client = client
        link.connect(device_key)
        print("[KE] session established")
        rsp = link.command(args.cmd)
        print(f"[RX] {args.cmd}: {describe(rsp)}")
        return 0 if rsp["status"] == 0 else 1
    except SessionError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1
    finally:
        if client:
            client.loop_stop()
            client.disconnect()


if __name__ == "__main__":
    sys.exit(main())
