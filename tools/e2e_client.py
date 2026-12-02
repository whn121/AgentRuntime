#!/usr/bin/env python3
"""端到端客户端：向 Runtime 网关发一个 agent 任务，打印响应帧。"""
import json
import socket
import struct
import sys

HOST = "127.0.0.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8080
TASK = sys.argv[1] if len(sys.argv) > 1 else "agent:24 层 2 头 64 维 fp16 每 token 多少字节"

TYPES = {0x03: "ERROR", 0x05: "RESP", 0x06: "FAILED", 0x09: "ACCEPTED"}

payload = TASK.encode()
body_len = 6 + len(payload)
frame = struct.pack(">IHI", body_len, 0x04, 1) + payload

s = socket.create_connection((HOST, PORT), timeout=180)
s.sendall(frame)

buf = b""
while len(buf) < 4:
    chunk = s.recv(65536)
    if not chunk:
        break
    buf += chunk

if len(buf) < 4:
    print("no response")
    sys.exit(1)

body_len = struct.unpack(">I", buf[:4])[0]
while len(buf) < 4 + body_len:
    chunk = s.recv(65536)
    if not chunk:
        break
    buf += chunk

typ, rid = struct.unpack(">HI", buf[4:10])
text = buf[10:4 + body_len].decode("utf-8", "replace")
print(f"type={TYPES.get(typ, hex(typ))} id={rid}")
print(f"payload: {text[:400]}")
