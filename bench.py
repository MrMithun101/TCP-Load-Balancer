import socket
import time

COUNT = 1000
success = 0
start = time.time()

for i in range(COUNT):
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.connect(('localhost', 8080))
        s.send(b'GET / HTTP/1.0\r\nHost: localhost\r\n\r\n')
        response = s.recv(4096)
        if response:
            success += 1
        s.close()
    except:
        pass

elapsed = time.time() - start
print(f"Completed {success}/{COUNT} requests in {elapsed:.2f}s")
print(f"Requests/sec: {success/elapsed:.0f}")
