import argparse
import shutil
import struct
from pathlib import Path


def struct_pack_string(string, max_len=None):
    if max_len is None:
        max_len = len(string)
    else:
        assert len(string) <= max_len

    left_num = max_len - len(string)
    out_bytes = None
    for char in string:
        out_bytes = struct.pack("b", ord(char)) if out_bytes is None else out_bytes + struct.pack("b", ord(char))
    for _ in range(left_num):
        out_bytes += struct.pack("x")
    return out_bytes


def get_model_format(filename):
    with open(filename, "rb") as f:
        data = f.read(4)
    fmt = data.decode("utf-8")
    if fmt != "EDL1" and fmt != "EDL2":
        raise RuntimeError("Wrong model format.")
    return fmt


def read_data(filename, fmt):
    with open(filename, "rb") as f:
        data = f.read()
    if fmt == "EDL2" and len(data) % 16 != 0:
        padding = 16 - len(data) % 16
        data += struct.pack("x") * padding
    return data


def pack_models(model_path_or_dir, out_file="models.espdl"):
    if len(model_path_or_dir) == 1:
        only = Path(model_path_or_dir[0])
        if only.is_file():
            out_path = Path(out_file)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(only, out_file)
            return
        model_files = sorted(list(only.glob("*.espdl")))
    else:
        model_files = []
        for p in sorted(model_path_or_dir):
            p = Path(p)
            assert p.is_file(), "invalid model_path."
            model_files.append(p)

    model_formats = [get_model_format(f) for f in model_files]
    fmt = model_formats[0]
    for m in model_formats[1:]:
        if fmt != m:
            raise RuntimeError("All packed model format should be same.")

    model_names = []
    model_bins = []
    name_length = 0
    for f in model_files:
        model_names.append(f.name)
        model_bins.append(read_data(f, fmt))
        name_length += len(f.name)
        print(f.name)

    model_num = len(model_names)
    header_bin = struct_pack_string("PDL1" if fmt == "EDL1" else "PDL2", 4)
    header_bin += struct.pack("I", model_num)
    name_offset = 4 + 4 + model_num * 12
    if fmt == "EDL1":
        data_offset = name_offset + name_length
        padding_bin = b""
    else:
        data_offset = (name_offset + name_length + 15) & ~15
        padding_bin = struct.pack("x") * (data_offset - name_offset - name_length)

    name_bin = None
    data_bin = None
    for idx, name in enumerate(model_names):
        name_bin = struct_pack_string(name, len(name)) if name_bin is None else name_bin + struct_pack_string(name, len(name))
        if idx > 0:
            name_offset += len(model_names[idx - 1])
        data_bin = model_bins[idx] if data_bin is None else data_bin + model_bins[idx]
        if idx > 0:
            data_offset += len(model_bins[idx - 1])
        header_bin += struct.pack("I", data_offset)
        header_bin += struct.pack("I", name_offset)
        header_bin += struct.pack("I", len(name))

    out_bin = header_bin + name_bin + padding_bin + data_bin
    out_path = Path(out_file)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with open(out_file, "wb") as f:
        f.write(out_bin)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="esp-dl model package tool")
    parser.add_argument("-m", "--model_path", type=str, nargs="+", help="the path of model files")
    parser.add_argument("-o", "--out_file", type=str, default="models.espdl", help="the path of binary file")
    args = parser.parse_args()
    pack_models(args.model_path, out_file=args.out_file)
