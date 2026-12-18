#!/usr/bin/env python3
"""Fast unit tests for BSD VM test helpers (no QEMU or network required)."""
import gzip
import importlib.util
import io
import os
import shutil
import struct
import sys
import tarfile
import tempfile


def load_module():
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location(
        "test_bsd_vm", os.path.join(here, "test_bsd_vm.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_ar(members):
    out = bytearray(b"!<arch>\n")
    for name, data in members:
        hdr = f"{name:<16}{0:<12}{0:<6}{0:<6}{'100644':<8}{len(data):<10}`\n"
        out += hdr.encode("ascii")
        out += data
        if len(data) & 1:
            out += b"\n"
    return bytes(out)


def main():
    mod = load_module()
    with tempfile.TemporaryDirectory() as td:
        # gzip decompression is cached and writes atomically via .part.
        src = os.path.join(td, "x.gz")
        dst = os.path.join(td, "x.img")
        with gzip.open(src, "wb") as f:
            f.write(b"firmware-bytes" * 100)
        mod.decompress_gzip(src, dst)
        assert open(dst, "rb").read() == b"firmware-bytes" * 100
        os.unlink(src)
        mod.decompress_gzip(src, dst)  # existing cache is reused
        assert not os.path.exists(dst + ".part")

        # Debian ar/data.tar extraction, including cache reuse in prepare_rv64_firmware.
        payload = b"UBOOT-ELF" * 32
        tar_buf = io.BytesIO()
        with tarfile.open(fileobj=tar_buf, mode="w:gz") as tar:
            info = tarfile.TarInfo("./usr/lib/u-boot/qemu-riscv64_smode/uboot.elf")
            info.size = len(payload)
            tar.addfile(info, io.BytesIO(payload))
        deb = os.path.join(td, "u-boot.deb")
        with open(deb, "wb") as f:
            f.write(make_ar([("debian-binary", b"2.0\n"),
                             ("data.tar.gz", tar_buf.getvalue())]))
        elf = os.path.join(td, "uboot.elf")
        assert mod.extract_deb_file(deb, "/qemu-riscv64_smode/uboot.elf", elf)
        assert open(elf, "rb").read() == payload
        assert not mod.extract_deb_file(deb, "/missing.elf", os.path.join(td, "no"))

        # Firmware discovery honours explicit overrides and rejects missing paths.
        fake_fw = os.path.join(td, "edk2.fd")
        open(fake_fw, "wb").write(b"fw")
        old_bios = os.environ.get("CF_AARCH64_BIOS")
        old_cache = mod.CACHE
        old_deburl = mod.RV64_UBOOT_DEB_URL
        old_find_os = mod.find_opensbi_firmware
        old_find_ub = mod.find_rv64_uboot
        try:
            os.environ["CF_AARCH64_BIOS"] = fake_fw
            assert mod.find_aarch64_firmware() == fake_fw
            os.environ["CF_AARCH64_BIOS"] = os.path.join(td, "absent.fd")
            assert mod.find_aarch64_firmware() is None
            os.environ.pop("CF_AARCH64_BIOS", None)

            mod.CACHE = os.path.join(td, "cache")
            mod.find_opensbi_firmware = lambda: fake_fw
            mod.find_rv64_uboot = lambda: None
            # Populate the cache directly, then ensure prepare uses it without fetch.
            fwdir = os.path.join(mod.CACHE, "riscv64-fw")
            os.makedirs(fwdir)
            cached = os.path.join(fwdir, "uboot.elf")
            open(cached, "wb").write(payload)
            mod.RV64_UBOOT_DEB_URL = "file:///definitely-not-fetched"
            assert mod.prepare_rv64_firmware() == (fake_fw, cached)

            # Fresh cache extracts from a local deb without network.
            shutil.rmtree(mod.CACHE)
            os.makedirs(fwdir)
            local_deb = os.path.join(fwdir, "u-boot-qemu.deb")
            shutil.copy2(deb, local_deb)
            mod.fetch = lambda url, dest: None
            assert mod.prepare_rv64_firmware() == (fake_fw, cached)
            assert open(cached, "rb").read() == payload
        finally:
            mod.CACHE = old_cache
            mod.RV64_UBOOT_DEB_URL = old_deburl
            mod.find_opensbi_firmware = old_find_os
            mod.find_rv64_uboot = old_find_ub
            if old_bios is None:
                os.environ.pop("CF_AARCH64_BIOS", None)
            else:
                os.environ["CF_AARCH64_BIOS"] = old_bios

        # FAT16 seed: valid boot sector, file contents and LFN present.
        seed = os.path.join(td, "seed")
        os.makedirs(seed)
        blob = bytes(range(256)) * 20
        open(os.path.join(seed, "long-firmware-name.bin"), "wb").write(blob)
        img = os.path.join(td, "seed.img")
        mod.make_fat16_seed(seed, img, size_mb=16)
        b = open(img, "rb").read()
        assert b[510:512] == b"\x55\xaa"
        assert struct.unpack_from("<H", b, 11)[0] == 512
        assert struct.unpack_from("<H", b, 17)[0] == 512
        assert blob in b
        assert "long-".encode("utf-16le") in b
        mod.make_fat16_seed(seed, img, size_mb=16)  # rewrites cleanly
        assert blob in open(img, "rb").read()

        # Retry wrapper retries AssertionError up to the requested count.
        calls = []
        def flaky():
            calls.append(1)
            if len(calls) < 2:
                raise AssertionError("transient")
            return "ok"
        assert mod.retry_boot(flaky, attempts=2) == "ok"
        assert len(calls) == 2
        def always():
            raise AssertionError("permanent")
        try:
            mod.retry_boot(always, attempts=2)
        except AssertionError as e:
            assert "permanent" in str(e)
        else:
            raise AssertionError("retry_boot did not propagate failure")
    print("[PASS] BSD VM helper unit tests (gzip/deb/firmware/FAT16/retry)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
