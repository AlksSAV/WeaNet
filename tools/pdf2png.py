import pypdfium2 as pdfium

SRC = r"D:\GitHub\WeaNet\datasheet\wiki.pdf"
pdf = pdfium.PdfDocument(SRC)
print("pages:", len(pdf))
# первые 12 страниц -> PNG
for i in range(min(12, len(pdf))):
    page = pdf[i]
    img = page.render(scale=2.0).to_pil()
    out = rf"D:\GitHub\WeaNet\datasheet\wiki_p{i+1:02d}.png"
    img.save(out)
    print(out, img.size)
