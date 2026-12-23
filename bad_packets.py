import socket
target = ("127.0.0.1", 49500)
samples = [b"", b"bad data\n", b"ITTOP|1|MSG|7\n", b"ITTOP|1|MSG|1206|Ivan|unfinished"]
for data in samples:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.sendto(data, target)
    with socket.create_connection(target, timeout=4) as tcp:
        tcp.sendall(data)
        if not data:
            tcp.shutdown(socket.SHUT_WR)
        if tcp.recv(1024):
            raise RuntimeError("Ответ на ошибочный пакет")
with socket.create_connection(target, timeout=4) as tcp:
    tcp.sendall(b"ITTOP|1|MSG|1206|Ivan|OK\n")
    assert tcp.makefile("rb").readline(4097).startswith(b"ITTOP|1|ACK|"), "Нет ACK"
