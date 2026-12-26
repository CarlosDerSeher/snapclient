"""gzip_page.py IN OUT: compress a web page; same input, same output."""
import gzip
import pathlib
import sys

src, dst = map(pathlib.Path, sys.argv[1:3])
dst.parent.mkdir(parents=True, exist_ok=True)
data = gzip.compress(src.read_bytes(), 9, mtime=0)
if not dst.exists() or dst.read_bytes() != data:
    dst.write_bytes(data)
