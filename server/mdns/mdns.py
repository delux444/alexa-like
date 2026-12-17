import os
import signal
import socket
import sys

from zeroconf import ServiceInfo, Zeroconf

def lan_ip():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]

ip = lan_ip()
port = int(os.environ.get("VOICE_SERVER_PORT", "8765"))

info = ServiceInfo(
    "_hestia._tcp.local.",
    "Hestia._hestia._tcp.local.",
    addresses=[socket.inet_aton(ip)],
    port=port,
    server="hestia.local.",
)

signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))

zc = Zeroconf(interfaces=[ip])
try:
    zc.register_service(info)
    print(f"mDNS: Hestia -> hestia.local ({ip}:{port})")
    signal.pause()
finally:
    zc.unregister_service(info)
    zc.close()