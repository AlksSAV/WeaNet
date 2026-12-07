from pypdf import PdfReader
import sys

SRC = sys.argv[1]
DST = sys.argv[2]

reader = PdfReader(SRC)
print("pages:", len(reader.pages))
parts = []
for i, page in enumerate(reader.pages):
    parts.append(f"\n===== PAGE {i+1} =====\n" + (page.extract_text() or ""))
full = "".join(parts)
open(DST, "w", encoding="utf-8").write(full)
print("chars:", len(full))
