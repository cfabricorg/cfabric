#!/usr/bin/env python3
"""Run a Windows ARM64 executable inside a QEMU ARM64 VM over SSH.

This is an optional local/CI harness for the CF_WIN_ARM64_RUNNER hook used by
tests/linker/test_windows_other_targets.py.  It boots an existing Windows
ARM64 image with EDK2 AArch64 firmware, copies the executable over OpenSSH,
runs it on the guest, and prints the guest's stdout.  The image must already
have OpenSSH Server enabled and the configured public key in the user's
authorized_keys file.

Required environment:
  CF_WIN_ARM64_IMAGE   path to a qcow2/raw Windows ARM64 system image
  CF_WIN_ARM64_BIOS    path to EDK2 edk2-aarch64-code.fd (or QEMU_EFI.fd)

Optional environment:
  CF_WIN_ARM64_VARS    path to a writable EDK2 vars template (copied first)
  CF_WIN_ARM64_USER    SSH user (default: cfabric)
  CF_WIN_ARM64_SSH_KEY private key path (default: use ssh-agent/default keys)
  CF_WIN_ARM64_SSH_PORT host forwarded port (default: 2222)
  CF_WIN_ARM64_QEMU    qemu-system-aarch64 binary (default: QEMU or PATH)
  CF_WIN_ARM64_MEMORY  guest RAM in MiB (default: 2048)
  CF_WIN_ARM64_SMP     guest vCPUs (default: 2)
  CF_WIN_ARM64_BOOT_TIMEOUT  seconds to wait for SSH (default: 180)
  CF_WIN_ARM64_QEMU_ARGS extra QEMU arguments (default: -device virtio-gpu-pci -display none)
  CF_WIN_ARM64_KEEP_VM keep the VM running on exit (default: unset)

Exit status 77 means required assets/tools are unavailable (the test suite
reports a skip); otherwise the remote program's exit status is propagated.
"""
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import time


def find_qemu():
    override = os.environ.get("CF_WIN_ARM64_QEMU")
    if override:
        return override if shutil.which(override) or os.path.exists(override) else None
    return shutil.which("qemu-system-aarch64")


def find_bios():
    explicit = os.environ.get("CF_WIN_ARM64_BIOS")
    if explicit:
        return explicit if os.path.exists(explicit) else None
    candidates = [
        "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
        "/usr/local/share/qemu/edk2-aarch64-code.fd",
        "/usr/share/qemu-efi-aarch64/QEMU_EFI.fd",
        "/usr/share/qemu-efi-aarch64/QEMU_EFI.silent.fd",
        "/usr/share/AAVMF/AAVMF_CODE.fd",
        "/usr/share/edk2/aarch64/QEMU_EFI.fd",
        "/usr/share/qemu/edk2-aarch64-code.fd",
    ]
    for path in candidates:
        if os.path.exists(path):
            return path
    return None


def ssh_opts(port, key):
    opts = ["-p", str(port), "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
            "-o", "ConnectTimeout=5", "-o", "LogLevel=ERROR"]
    if key:
        opts += ["-i", key, "-o", "IdentitiesOnly=yes"]
    return opts


def main():
    if len(sys.argv) < 2 or sys.argv[1] in ("-h", "--help"):
        print("usage: run_windows_arm64_vm.py <windows-arm64.exe>", file=sys.stderr)
        return 2
    exe = sys.argv[-1]
    if not os.path.exists(exe):
        print(f"[cf-win-arm64-vm] executable not found: {exe}", file=sys.stderr)
        return 2
    image = os.environ.get("CF_WIN_ARM64_IMAGE")
    qemu = find_qemu()
    bios = find_bios()
    ssh = shutil.which("ssh")
    scp = shutil.which("scp")
    if not qemu or not bios or not image or not os.path.exists(image):
        print("[SKIP] Windows ARM64 QEMU runner needs qemu-system-aarch64, "
              "EDK2 AArch64 firmware (CF_WIN_ARM64_BIOS) and a Windows ARM64 "
              "image (CF_WIN_ARM64_IMAGE)", file=sys.stderr)
        return 77
    if not ssh or not scp:
        print("[SKIP] Windows ARM64 QEMU runner needs ssh and scp", file=sys.stderr)
        return 77

    user = os.environ.get("CF_WIN_ARM64_USER", "cfabric")
    key = os.environ.get("CF_WIN_ARM64_SSH_KEY")
    port = int(os.environ.get("CF_WIN_ARM64_SSH_PORT", "2222"))
    memory = os.environ.get("CF_WIN_ARM64_MEMORY", "2048")
    smp = os.environ.get("CF_WIN_ARM64_SMP", "2")
    wait_s = float(os.environ.get("CF_WIN_ARM64_BOOT_TIMEOUT", "180"))
    extra = shlex.split(os.environ.get("CF_WIN_ARM64_QEMU_ARGS",
                                       "-device virtio-gpu-pci -display none"))
    vars_src = os.environ.get("CF_WIN_ARM64_VARS")
    tmpdir = tempfile.mkdtemp(prefix="cf-win-arm64-")
    vars_tmp = None
    if vars_src and os.path.exists(vars_src):
        vars_tmp = os.path.join(tmpdir, "vars.fd")
        shutil.copyfile(vars_src, vars_tmp)
    cmd = [qemu, "-M", "virt", "-cpu", "max", "-m", memory, "-smp", smp,
           "-drive", f"if=pflash,format=raw,readonly=on,file={bios}"]
    if vars_tmp:
        cmd += ["-drive", f"if=pflash,format=raw,file={vars_tmp}"]
    cmd += ["-drive", f"if=virtio,format=qcow2,file={image},snapshot=on",
            "-device", "virtio-net-pci,netdev=net0",
            "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{port}-:22",
            "-monitor", "none", "-serial", "none"] + extra
    target = f"{user}@127.0.0.1"
    opts = ssh_opts(port, key)
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + wait_s
        ready = False
        while time.time() < deadline:
            if proc.poll() is not None:
                print(f"[cf-win-arm64-vm] QEMU exited with status {proc.returncode}",
                      file=sys.stderr)
                return 1
            probe = subprocess.run([ssh, *opts, target, "cmd /c echo ready"],
                                   capture_output=True, text=True, timeout=15)
            if probe.returncode == 0:
                ready = True
                break
            time.sleep(2)
        if not ready:
            print("[cf-win-arm64-vm] timed out waiting for SSH", file=sys.stderr)
            return 1
        remote = "C:/Windows/Temp/cfabric-arm64-run.exe"
        up = subprocess.run([scp, "-P", str(port), "-o", "StrictHostKeyChecking=no",
                             "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
                             "-o", "LogLevel=ERROR"]
                            + (["-i", key, "-o", "IdentitiesOnly=yes"] if key else [])
                            + [exe, f"{target}:{remote}"],
                            capture_output=True, text=True, timeout=120)
        if up.returncode != 0:
            print(f"[cf-win-arm64-vm] scp failed: {up.stderr.strip()}",
                  file=sys.stderr)
            return 1
        run = subprocess.run([ssh, *opts, target, remote],
                             capture_output=True, text=True, timeout=120)
        sys.stdout.write(run.stdout)
        sys.stdout.flush()
        if run.stderr:
            sys.stderr.write(run.stderr)
        if not os.environ.get("CF_WIN_ARM64_KEEP_VM"):
            subprocess.run([ssh, *opts, target, "cmd /c del /f /q " + remote],
                           capture_output=True, timeout=30)
        return run.returncode
    finally:
        if not os.environ.get("CF_WIN_ARM64_KEEP_VM"):
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
        if vars_tmp:
            try:
                os.unlink(vars_tmp)
            except OSError:
                pass
        try:
            os.rmdir(tmpdir)
        except OSError:
            pass


if __name__ == "__main__":
    sys.exit(main())
