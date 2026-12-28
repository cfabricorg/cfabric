#!/usr/bin/env python3
"""Exercise native package discovery through the compiler and linker."""
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CFABRIC = ROOT / "cfabric"


def check_libcurl(root, pc, run):
    (root / "lookup.c").write_text(
        "#include <curl/curl.h>\n"
        "#ifdef LIBCURL_VERSION\n#error unexpected host header\n#endif\n"
        "int main(void) { return 0; }\n")
    run(CFABRIC, "-nostdinc", "lookup.c")
    (root / "local/curl").mkdir(parents=True)
    (root / "local/curl/curl.h").write_text("#error project header selected\n")
    assert "project header selected" in run(CFABRIC, "-Ilocal", "lookup.c", code=1)

    # Exercise the installed header, including the variadic option API,
    # without requiring a network connection or a particular curl version.
    (root / "curl_test.c").write_text("""\
#include <curl/curl.h>
int main(void) {
    CURL *easy = curl_easy_init();
    if (!easy) return 1;
    CURLcode rc = curl_easy_setopt(easy, CURLOPT_URL, "file:///dev/null");
    curl_easy_cleanup(easy);
    return rc != CURLE_OK;
}
""")
    probe = subprocess.run(["cc", "-o", "reference", "curl_test.c", "-lcurl"],
                           cwd=root, capture_output=True, timeout=30)
    if probe.returncode:
        print("SKIP: system cc cannot build against libcurl")
        return
    run("./reference")
    run(CFABRIC, "-o", "curl_test", "curl_test.c", "-lcurl")
    run("./curl_test")

    # Model a package that adds a system root also containing libc headers.
    (pc / "libcurl.pc").write_text(
        "Name: libcurl\nVersion: 1\nCflags: -I/usr/include\nLibs: -lcurl\n")
    run(CFABRIC, "--pkg", "libcurl", "curl_test.c")
    run(CFABRIC, "--pkg", "libcurl", "-o", "curl_pkg", "curl_test.c")
    run("./curl_pkg")
    print("PASS: native -lcurl and --pkg libcurl with installed headers")


def main():
    with tempfile.TemporaryDirectory(prefix="cf-pkg-config-") as work:
        root = Path(work)
        pc = root / "pkgconfig"
        inc = root / "include dir"
        shims = root / "bin"
        for directory in (pc, inc, shims):
            directory.mkdir()
        shim = shims / "pkg-config"
        shim.write_text("#!/bin/sh\nexit 99\n")
        shim.chmod(0o755)
        env = {**os.environ, "PATH": f"{shims}:{os.environ['PATH']}",
               "PKG_CONFIG_PATH": str(pc), "PKG_CONFIG_LIBDIR": ""}

        def run(*cmd, output="", code=0):
            result = subprocess.run(cmd, cwd=root, env=env, capture_output=True, text=True, timeout=30)
            assert result.returncode == code and result.stdout == output, (
                result.args, result.returncode, result.stdout, result.stderr)
            return result.stderr

        # Use a native library so both runtime loading and the AOT linker need
        # the package's linker arguments. Its private dependency has no library.
        lib = "libcfabric_pkg_fixture.dylib" if sys.platform == "darwin" else "libcfabric_pkg_fixture.so"
        (root / "helper.c").write_text("int pkg_value(void) { return 40; }\n")
        if sys.platform == "darwin":
            run("cc", "-dynamiclib", "-install_name", str(root / lib), "-o", lib, "helper.c")
        else:
            run("cc", "-fPIC", "-shared", "-Wl,-rpath," + str(root), "-o", lib, "helper.c")

        var = "$" + "{"
        (inc / "pkg_value.h").write_text("extern int pkg_value(void);\n")
        (pc / "fixture.pc").write_text(
            "Name: fixture\nVersion: 1.0\n"
            "Requires: fixture-public >= 2.0 # version constraint\n"
            "Requires.private: fixture-private\n"
            f'prefix={var}pcfiledir}}/..\nCflags: -I"{var}prefix}}/include dir" -DMAIN_VALUE=1\n'
        )
        (pc / "fixture-public.pc").write_text(
            "Name: public\nVersion: 2.10\n"
            f'Libs: -L"{var}pcfiledir}}/.." -lcfabric_pkg_fixture\n'
        )
        (pc / "fixture-private.pc").write_text(
            "Name: private\nVersion: 1\nCflags: -DPRIVATE_VALUE=1\nLibs: -lcfabric_pkg_not_installed\n"
        )
        (pc / "bad.pc").write_text("Name: bad\nVersion: 1\nRequires: fixture-public >= 3\n")
        (root / "demo.c").write_text(
            '#include "pkg_value.h"\n'
            "int main(void) { return pkg_value() + MAIN_VALUE + PRIVATE_VALUE; }\n"
        )
        run(CFABRIC, "--pkg", "fixture", "demo.c", code=42)
        assert "pkg-config found 'fixture-public' 2.10" in run(CFABRIC, "--pkg=bad", "demo.c", code=1)
        if platform.machine() in ("arm64", "aarch64", "x86_64", "amd64"):
            env["LD_LIBRARY_PATH"] = str(root)
            for args, exe in (([], "demo"), (["--link"], "linked")):
                run(CFABRIC, "--pkg=fixture", *args, "-o", exe, "demo.c")
                run("./" + exe, code=42)
            run(CFABRIC, "--pkg=fixture", "-shared", "-o", "demo.so", "demo.c")
            run(sys.executable, "-c", "import ctypes, sys; sys.exit(ctypes.CDLL('./demo.so').main())",
                code=42)
            if sys.platform == "linux":
                check_libcurl(root, pc, run)
    print("PASS: native pkg-config package flags, dependencies, and version checks")


if __name__ == "__main__":
    main()
