"""Run python3 design/export.py with librsvg installed to refresh Blitz artwork."""
from pathlib import Path
from struct import pack, unpack
from subprocess import check_output
from zipfile import ZipFile, ZIP_DEFLATED

design = Path(__file__).resolve().parent
root = design.parent
master = design / "blitz.svg"
extension = root / "browser-extension"
social = design / "social"
social.mkdir(exist_ok=True)
build = root / "build"
build.mkdir(exist_ok=True)


def render(size):
    png = check_output(["rsvg-convert", "-w", str(size), str(master)])
    if unpack(">II", png[16:24]) != (size, size):
        raise ValueError(f"Expected square {size}px image")
    return png


icons = {size: render(size) for size in (16, 24, 32, 48, 64, 128, 256)}
for size, png in icons.items():
    if size < 256:
        (extension / f"blitz-{size}.png").write_bytes(png)

# ICO directory entries point at complete PNGs. A dimension of zero means 256.
directory = bytearray(pack("<HHH", 0, 1, len(icons)))
offset = 6 + 16 * len(icons)
for size, png in icons.items():
    directory.extend(pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(png), offset))
    offset += len(png)
(design / "blitz.ico").write_bytes(directory + b"".join(icons.values()))

with ZipFile(build / "blitz-social-icons.zip", "w", ZIP_DEFLATED) as archive:
    archive.write(master, master.name)
    for size in (180, 192, 256, 320, 400, 512, 800, 1024, 1080, 2048):
        path = social / f"blitz-{size}.png"
        path.write_bytes(render(size))
        archive.write(path, path.name)
