"""Чтение с задержкой и сбросом."""
import sys, time
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM33"
BAUD = int(sys.argv[2]) if len(sys.argv) > 2 else 115200

s = serial.Serial()
s.port = PORT
s.baudrate = BAUD
s.timeout = 0.5
s.open()

# Даем время чипу запуститься
time.sleep(2)

s.reset_input_buffer()
print("--- START ---", flush=True)

end = time.time() + 25
buf = bytearray()
while time.time() < end:
    chunk = s.read(4096)
    if chunk:
        buf.extend(chunk)
    time.sleep(0.1)

s.close()
text = buf.decode("utf-8", errors="replace")
print(text, flush=True)
print(f"--- {len(buf)} bytes ---", flush=True)
