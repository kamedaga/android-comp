"""Private host peers shared by the native and Linux guest tests."""
import socket
from threading import Thread
import sys

def serve_tcp(listener):
    conn, _ = listener.accept()
    with conn:
        while data := conn.recv(65536):
            conn.sendall(data)

def serve_udp(listener):
    data, addr = listener.recvfrom(65535)
    listener.sendto(data, addr)

def start():
    tcp = socket.socket()
    udp = socket.socket(type=socket.SOCK_DGRAM)
    tcp.bind(('127.0.0.1', 0))
    tcp.listen()
    udp.bind(tcp.getsockname())
    port = tcp.getsockname()[1]
    for server, sock in [(serve_udp, udp), (serve_tcp, tcp)]:
        Thread(target=server, args=(sock,), daemon=True).start()
    return port


if __name__ == "__main__":
    print(start(), flush=True)
    sys.stdin.read()
