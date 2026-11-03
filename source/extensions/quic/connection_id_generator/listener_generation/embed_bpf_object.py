"""Writes a C header that embeds the routing program object as route_bpf_data."""

import sys


def main(src, out):
    with open(src, "rb") as f:
        data = f.read()
    with open(out, "w") as f:
        f.write("static const unsigned char route_bpf_data[] = {")
        f.write(",".join(str(byte) for byte in data))
        f.write("};\nstatic const unsigned int route_bpf_data_len = ")
        f.write("sizeof(route_bpf_data);\n")


if __name__ == "__main__":
    main(*sys.argv[1:])
