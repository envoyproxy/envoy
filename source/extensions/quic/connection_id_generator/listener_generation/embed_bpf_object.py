"""Writes a C header that embeds a BPF object."""

import os
import sys


def main(src, out):
    name = os.path.basename(out).removesuffix("_embedded.h")
    with open(src, "rb") as f:
        data = f.read()
    with open(out, "w") as f:
        f.write(f"static const unsigned char {name}_data[] = {{")
        f.write(",".join(str(byte) for byte in data))
        f.write(f"}};\nstatic const unsigned int {name}_data_len = ")
        f.write(f"sizeof({name}_data);\n")


if __name__ == "__main__":
    main(*sys.argv[1:])
