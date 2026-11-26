#!/usr/bin/env python3
"""
=========================================================================================
Smart-Sanitation eSOS — MQTT Mockup & Diagnostic Test Script (Zero Dependencies)
Project : Desain Proyek 2 (Kelompok 4 FTUI - Gasal 2026/2027)
Purpose : Menguji koneksi Broker Mosquitto MQTT 3.1.1 tanpa perlu ESP32 fisik atau pip.
          Mendukung:
            1. Mode 'selftest' (default): Subscribe esos/# + Publish mockup lengkap & verifikasi loopback.
            2. Mode 'pub'               : Simulasi kontinyu Node WC -> Gateway -> MQTT Broker.
            3. Mode 'sub'               : Monitor/Sniffer semua pesan pada topik esos/#.
            4. Mode 'cmd'               : Mengirim perintah downlink aktuator servo (LOCK/UNLOCK/FLUSH).

Contoh Penggunaan:
  python mqtt_mockup_test.py
  python mqtt_mockup_test.py --host 192.168.101.100 --port 1883
  python mqtt_mockup_test.py --mode pub --interval 2 --count 10
  python mqtt_mockup_test.py --mode sub
  python mqtt_mockup_test.py --mode cmd --cmd-id 1 --param 90
=========================================================================================
"""

import argparse
import json
import random
import socket
import struct
import sys
import threading
import time

# Peta Kode Balasan CONNACK MQTT 3.1.1
CONNACK_CODES = {
    0: "Connection Accepted (SUKSES)",
    1: "Refused: Unacceptable protocol version",
    2: "Refused: Identifier rejected",
    3: "Refused: Server unavailable",
    4: "Refused: Bad username or password",
    5: "Refused: Not authorized",
}


def encode_remaining_length(length: int) -> bytes:
    out = bytearray()
    while True:
        byte = length % 128
        length //= 128
        if length > 0:
            byte |= 0x80
        out.append(byte)
        if length == 0:
            break
    return bytes(out)


def read_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("Koneksi TCP ditutup oleh broker.")
        buf.extend(chunk)
    return bytes(buf)


def encode_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("!H", len(b)) + b


class SimpleMQTTClient:
    """Klien MQTT 3.1.1 ringan berbasis socket standar Python (tanpa library eksternal)."""

    def __init__(self, host: str, port: int, client_id: str, username: str = "", password: str = "", timeout: float = 5.0):
        self.host = host
        self.port = port
        self.client_id = client_id
        self.username = username
        self.password = password
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self._packet_id = 0
        self._lock = threading.Lock()
        self.running = False

    def _next_packet_id(self) -> int:
        self._packet_id = (self._packet_id % 65535) + 1
        return self._packet_id

    def connect(self) -> float:
        t0 = time.perf_counter()
        self.sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        tcp_ms = (time.perf_counter() - t0) * 1000.0
        print(f"[TCP OK] Terhubung ke {self.host}:{self.port} dalam {tcp_ms:.1f} ms")

        # Bangun paket CONNECT MQTT 3.1.1
        connect_flags = 0x02  # Clean Session = 1
        payload = encode_str(self.client_id)
        if self.username:
            connect_flags |= 0x80
            payload += encode_str(self.username)
            if self.password:
                connect_flags |= 0x40
                payload += encode_str(self.password)

        var_header = encode_str("MQTT") + bytes([0x04, connect_flags]) + struct.pack("!H", 60)
        rem = var_header + payload
        pkt = bytes([0x10]) + encode_remaining_length(len(rem)) + rem

        t1 = time.perf_counter()
        self.sock.sendall(pkt)

        # Baca CONNACK (4 bytes: 0x20, 0x02, flags, return_code)
        resp = read_exact(self.sock, 4)
        mqtt_ms = (time.perf_counter() - t1) * 1000.0
        if resp[0] != 0x20 or resp[1] != 0x02:
            raise RuntimeError(f"Respon CONNACK tidak valid: {resp.hex()}")

        rc = resp[3]
        desc = CONNACK_CODES.get(rc, f"Unknown code {rc}")
        if rc != 0:
            raise RuntimeError(f"[MQTT GAGAL] CONNACK rc={rc} ({desc})")

        print(f"[MQTT OK] Handshake CONNACK rc=0 ({desc}) dalam {mqtt_ms:.1f} ms")
        self.running = True
        return mqtt_ms

    def subscribe(self, topic: str, qos: int = 1) -> None:
        assert self.sock is not None
        pid = self._next_packet_id()
        rem = struct.pack("!H", pid) + encode_str(topic) + bytes([qos])
        pkt = bytes([0x82]) + encode_remaining_length(len(rem)) + rem
        with self._lock:
            self.sock.sendall(pkt)
        print(f"[MQTT SUB] Subscribe ke topik: '{topic}' (QoS {qos})")

    def publish(self, topic: str, message: str, qos: int = 1, retain: bool = False) -> None:
        assert self.sock is not None
        flags = (qos << 1) | (1 if retain else 0)
        header_byte = 0x30 | flags
        var_header = encode_str(topic)
        if qos > 0:
            pid = self._next_packet_id()
            var_header += struct.pack("!H", pid)
        body = var_header + message.encode("utf-8")
        pkt = bytes([header_byte]) + encode_remaining_length(len(body)) + body
        with self._lock:
            self.sock.sendall(pkt)

    def read_packet(self):
        """Membaca 1 paket dari broker. Mengembalikan tuple (pkt_type, data) atau None jika timeout."""
        assert self.sock is not None
        try:
            first = read_exact(self.sock, 1)[0]
        except socket.timeout:
            return None

        # Decode MQTT variable remaining length
        mult = 1
        rem_len = 0
        while True:
            b = read_exact(self.sock, 1)[0]
            rem_len += (b & 0x7F) * mult
            if (b & 0x80) == 0:
                break
            mult *= 128

        data = read_exact(self.sock, rem_len) if rem_len > 0 else b""
        pkt_type = (first >> 4) & 0x0F

        if pkt_type == 3:  # PUBLISH
            qos = (first >> 1) & 0x03
            tlen = struct.unpack("!H", data[0:2])[0]
            topic = data[2 : 2 + tlen].decode("utf-8", errors="replace")
            idx = 2 + tlen
            if qos > 0:
                pid = struct.unpack("!H", data[idx : idx + 2])[0]
                idx += 2
                # Kirim PUBACK untuk QoS 1
                with self._lock:
                    self.sock.sendall(bytes([0x40, 0x02]) + struct.pack("!H", pid))
            payload = data[idx:].decode("utf-8", errors="replace")
            return ("PUBLISH", (topic, payload))
        elif pkt_type == 4:  # PUBACK
            pid = struct.unpack("!H", data[0:2])[0]
            return ("PUBACK", pid)
        elif pkt_type == 9:  # SUBACK
            return ("SUBACK", data)
        elif pkt_type == 13:  # PINGRESP
            return ("PINGRESP", None)
        return ("OTHER", (pkt_type, data))

    def ping(self) -> None:
        if self.sock:
            with self._lock:
                self.sock.sendall(b"\xC0\x00")

    def disconnect(self) -> None:
        self.running = False
        if self.sock:
            try:
                with self._lock:
                    self.sock.sendall(b"\xE0\x00")
            except OSError:
                pass
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None


def build_telemetry_payload(node_code: str, seq: int, uptime: int, sos: int = 0) -> dict:
    """Format JSON persis sesuai kontrak Firmware Gateway & Backend Go eSOS."""
    return {
        "schema_version": 1,
        "node_code": node_code,
        "sequence_no": seq,
        "timestamp": int(time.time()),
        "uptime_seconds": uptime,
        "water_level_cm": round(random.uniform(25.0, 95.0), 1),
        "ammonia_ppm": round(random.uniform(5.0, 45.0), 2),
        "h2s_ppm": round(random.uniform(0.5, 15.0), 2),
        "battery_voltage": round(random.uniform(3.75, 4.18), 2),
        "sos_triggered": sos,
    }


def run_selftest(args):
    print("========================================================================")
    print(" Smart-Sanitation eSOS — UJI MOCKUP MQTT (SELF-TEST LOOPBACK)")
    print(f" Target Broker : {args.host}:{args.port}")
    print("========================================================================")

    received = []
    sub_ready = threading.Event()
    stop_flag = threading.Event()

    sub = SimpleMQTTClient(args.host, args.port, "eSOS_Mock_Sub", args.user, args.password, timeout=1.0)
    pub = SimpleMQTTClient(args.host, args.port, "eSOS_Mock_Pub", args.user, args.password, timeout=3.0)

    try:
        sub.connect()
        sub.subscribe("esos/#", qos=1)
    except Exception as e:
        print(f"[ERROR SUB] {e}")
        sys.exit(1)

    def listener():
        while not stop_flag.is_set():
            try:
                res = sub.read_packet()
                if not res:
                    continue
                ptype, pdata = res
                if ptype == "SUBACK":
                    sub_ready.set()
                elif ptype == "PUBLISH":
                    topic, payload = pdata
                    received.append((topic, payload))
                    print(f"  <-- [RX BROKER] Topic: {topic}")
                    print(f"                  Payload: {payload}")
            except Exception as e:
                if not stop_flag.is_set():
                    print(f"[RX ERROR] {e}")
                break

    t = threading.Thread(target=listener, daemon=True)
    t.start()
    sub_ready.wait(timeout=2.0)

    try:
        pub.connect()
        print("\n--- Mengirim 4 Skenario Paket Mockup eSOS ---")

        # 1. Status Gateway Online
        print("\n[TEST 1/4] Publish Status Gateway ONLINE...")
        pub.publish("esos/gateway_01/status", "ONLINE", qos=1)
        time.sleep(0.4)

        # 2. Telemetri Normal (Kontrak Gateway -> Server Go)
        print("\n[TEST 2/4] Publish Telemetri Normal (WC_01)...")
        tel_normal = build_telemetry_payload("WC_01", seq=101, uptime=120, sos=0)
        pub.publish("esos/gateway_01/WC_01/telemetry", json.dumps(tel_normal), qos=1)
        time.sleep(0.4)

        # 3. Telemetri Kondisi Darurat SOS
        print("\n[TEST 3/4] Publish Telemetri Darurat SOS (WC_01)...")
        tel_sos = build_telemetry_payload("WC_01", seq=102, uptime=130, sos=1)
        pub.publish("esos/gateway_01/nodes/telemetry", json.dumps(tel_sos), qos=1)
        time.sleep(0.4)

        # 4. Perintah Downlink Aktuator Servo (LOCK_DOOR 90 derajat)
        print("\n[TEST 4/4] Publish Komando Downlink Servo (LOCK_DOOR 90 deg)...")
        cmd_payload = {"node_code": "WC_01", "command_id": 1, "parameter": 90}
        pub.publish("esos/gateway_01/WC_01/command", json.dumps(cmd_payload), qos=1)
        time.sleep(0.6)

    finally:
        stop_flag.set()
        pub.disconnect()
        sub.disconnect()

    print("\n========================================================================")
    print(f" HASIL SELF-TEST: {len(received)}/4 paket berhasil diterima kembali dari Broker.")
    if len(received) >= 4:
        print(" STATUS: [LULUS 100%] Broker Mosquitto MQTT berjalan normal dan responsif!")
    else:
        print(" STATUS: [TIDAK LENGKAP] Periksa konfigurasi Mosquitto / Firewall port 1883.")
    print("========================================================================")


def run_publisher(args):
    print("========================================================================")
    print(f" Smart-Sanitation eSOS — SIMULATOR PUBLISHER MOCKUP ({args.host}:{args.port})")
    print(f" Topik: {args.topic} | Interval: {args.interval}s | Jumlah: {'Tak Terbatas' if args.count == 0 else args.count}")
    print(" Tekan Ctrl+C untuk berhenti.")
    print("========================================================================")

    pub = SimpleMQTTClient(args.host, args.port, "eSOS_Mock_Gateway", args.user, args.password)
    pub.connect()
    pub.publish("esos/gateway_01/status", "ONLINE", qos=1, retain=True)

    seq = (int(time.time()) - 1700000000) % 2000000000
    start_t = time.time()
    sent = 0
    try:
        while args.count == 0 or sent < args.count:
            seq += 1
            sent += 1
            uptime = int(time.time() - start_t)
            sos = 1 if (sent % 10 == 0) else 0
            payload = build_telemetry_payload(args.node, seq, uptime, sos=sos)
            raw = json.dumps(payload)
            pub.publish(args.topic, raw, qos=1)
            print(
                f"[TX #{sent}] Seq={seq} | H2O={payload['water_level_cm']} cm | "
                f"NH3={payload['ammonia_ppm']} ppm | H2S={payload['h2s_ppm']} ppm | "
                f"Batt={payload['battery_voltage']} V | SOS={sos}",
                flush=True,
            )
            time.sleep(args.interval)
    except KeyboardInterrupt:
        print("\n[INFO] Simulator dihentikan oleh pengguna.")
    finally:
        pub.disconnect()


def run_subscriber(args):
    print("========================================================================")
    print(f" Smart-Sanitation eSOS — LIVE MQTT MONITOR ({args.host}:{args.port})")
    print(f" Mendengarkan topik: {args.sub_topic} (Tekan Ctrl+C untuk berhenti)")
    print("========================================================================")

    sub = SimpleMQTTClient(args.host, args.port, "eSOS_Live_Monitor", args.user, args.password, timeout=2.0)
    sub.connect()
    sub.subscribe(args.sub_topic, qos=1)

    last_ping = time.time()
    try:
        while True:
            res = sub.read_packet()
            if res and res[0] == "PUBLISH":
                topic, payload = res[1]
                ts = time.strftime("%H:%M:%S")
                print(f"[{ts}] RX {topic} -> {payload}")
            if time.time() - last_ping >= 30:
                sub.ping()
                last_ping = time.time()
    except KeyboardInterrupt:
        print("\n[INFO] Monitor dihentikan oleh pengguna.")
    finally:
        sub.disconnect()


def run_command(args):
    cmd_names = {1: "LOCK_DOOR", 2: "UNLOCK_DOOR", 3: "FLUSH", 4: "DIRECT_ANGLE"}
    cmd_name = cmd_names.get(args.cmd_id, "UNKNOWN")
    topic = f"esos/gateway_01/{args.node}/command"
    payload = {"node_code": args.node, "command_id": args.cmd_id, "parameter": args.param}

    pub = SimpleMQTTClient(args.host, args.port, "eSOS_Cmd_Sender", args.user, args.password)
    pub.connect()
    raw = json.dumps(payload)
    pub.publish(topic, raw, qos=1)
    print(f"[CMD SENT] {cmd_name} -> Topic: {topic} | Payload: {raw}")
    time.sleep(0.3)
    pub.disconnect()


def main():
    parser = argparse.ArgumentParser(description="Mockup & Diagnostic Tool MQTT eSOS (Zero Dependencies)")
    parser.add_argument("--host", default="127.0.0.1", help="IP/Host MQTT Broker (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=1883, help="Port MQTT Broker (default: 1883)")
    parser.add_argument("--user", default="esos_gateway", help="Username MQTT (default: esos_gateway)")
    parser.add_argument("--password", default="gateway_secret", help="Password MQTT (default: gateway_secret)")
    parser.add_argument("--mode", choices=["selftest", "pub", "sub", "cmd"], default="selftest", help="Mode pengujian")
    parser.add_argument("--node", default="WC_01", help="Kode Node WC (default: WC_01)")
    parser.add_argument("--topic", default="esos/gateway_01/WC_01/telemetry", help="Topik publish telemetri")
    parser.add_argument("--sub-topic", default="esos/#", help="Topik subscribe monitor")
    parser.add_argument("--interval", type=float, default=2.0, help="Interval kirim detik (mode pub)")
    parser.add_argument("--count", type=int, default=0, help="Jumlah paket dikirim, 0 = tak terbatas (mode pub)")
    parser.add_argument("--cmd-id", type=int, default=1, choices=[1, 2, 3, 4], help="ID Perintah Servo (1=LOCK, 2=UNLOCK, 3=FLUSH, 4=ANGLE)")
    parser.add_argument("--param", type=int, default=90, help="Parameter sudut servo 0-180 (mode cmd)")

    args = parser.parse_args()
    try:
        if args.mode == "selftest":
            run_selftest(args)
        elif args.mode == "pub":
            run_publisher(args)
        elif args.mode == "sub":
            run_subscriber(args)
        elif args.mode == "cmd":
            run_command(args)
    except Exception as e:
        print(f"\n[GAGAL KONEKSI MQTT] {e}")
        print("Tips pengecekan:")
        print("  1. Pastikan layanan Mosquitto berjalan (Services -> Mosquitto Broker -> Running).")
        print("  2. Pastikan IP target benar (gunakan 127.0.0.1 untuk lokal, atau IP LAN laptop untuk uji WiFi).")
        print("  3. Jika uji dari perangkat lain di WiFi, pastikan Windows Firewall membuka TCP Port 1883.")
        sys.exit(1)


if __name__ == "__main__":
    main()
