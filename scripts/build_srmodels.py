#!/usr/bin/env python3
"""Pack the ESP-SR model directory into a flashable srmodels.bin image.

The image matches esp-sr's model_path.c srmodel_mmap_init format (see
esp-sr/model/pack_model.py). Only the models present under the given source
directory are packed, so the output stays small enough for the "model" flash
partition declared in partitions.csv.

Usage:
  python3 scripts/build_srmodels.py [-m lib/esp-sr/model] [-o build/srmodels.bin]
"""
import argparse
import os
import struct


def pack_string(text: str, size: int) -> bytes:
    raw = text.encode("utf-8")
    if len(raw) > size:
        raise ValueError(f"model/file name too long: {text}")
    return raw + b"\x00" * (size - len(raw))


def pack_models(model_path: str, out_file: str) -> None:
    models = {}
    for name in sorted(os.listdir(model_path)):
        model_dir = os.path.join(model_path, name)
        if not os.path.isdir(model_dir):
            continue
        files = {}
        for file_name in sorted(os.listdir(model_dir)):
            file_path = os.path.join(model_dir, file_name)
            if os.path.isfile(file_path):
                with open(file_path, "rb") as f:
                    files[file_name] = f.read()
        if files:
            models[name] = files
    if not models:
        raise SystemExit(f"no model directories found in {model_path}")

    file_count = sum(len(files) for files in models.values())
    header_len = 4 + len(models) * (32 + 4) + file_count * (32 + 4 + 4)

    header = bytearray(struct.pack("<I", len(models)))
    payload = bytearray()
    for model_name, files in models.items():
        header += pack_string(model_name, 32)
        header += struct.pack("<I", len(files))
        for file_name, data in files.items():
            header += pack_string(file_name, 32)
            header += struct.pack("<I", header_len + len(payload))
            header += struct.pack("<I", len(data))
            payload += data
    assert len(header) == header_len, (len(header), header_len)

    os.makedirs(os.path.dirname(os.path.abspath(out_file)), exist_ok=True)
    with open(out_file, "wb") as f:
        f.write(header + payload)
    print(f"packed {len(models)} model(s), {len(payload)} data bytes -> {out_file} ({len(header) + len(payload)} bytes)")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("-m", "--model-path", default="lib/esp-sr/model")
    parser.add_argument("-o", "--out-file", default="build/srmodels.bin")
    args = parser.parse_args()
    pack_models(args.model_path, args.out_file)


if __name__ == "__main__":
    main()
