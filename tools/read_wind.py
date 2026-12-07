"""Запись 30 секунд: накапливаем всё, потом парсим."""
import sys, time
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM33"
BAUD = int(sys.argv[2]) if len(sys.argv) > 2 else 115200
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 30.0

s = serial.Serial()
s.port = PORT
s.baudrate = BAUD
s.timeout = 0.2
s.open()

time.sleep(1.0)
s.reset_input_buffer()
print(f"--- запись {SECONDS} с, начинай дуть/вращать ---", flush=True)

buf = bytearray()
end = time.time() + SECONDS
while time.time() < end:
    chunk = s.read(512)
    if chunk:
        buf.extend(chunk)
s.close()

text = buf.decode("utf-8", errors="replace")
print(f"--- получено {len(buf)} байт ---\n")

# парсим построчно
wind = {}
for line in text.split("\n"):
    line = line.strip()
    for key in ("0x000B", "0x000C", "0x000D", "0x000E"):
        if line.startswith(key):
            # формат: 0x000B = 0x00E1 (  225)  ...
            try:
                dec = line.split("(")[1].split(")")[0].strip()
                wind[key] = dec
            except Exception:
                pass
    if line.startswith("0x000E"):
        # конец блока — печатаем строку из 4 значений
        b = wind.get("0x000B", "?")
        c = wind.get("0x000C", "?")
        d = wind.get("0x000D", "?")
        e = wind.get("0x000E", "?")
        print(f"speed={b:>6}  dir_fact={c:>5}  dir_us={d:>5}  compass={e:>5}")

print("\n--- готово ---")
