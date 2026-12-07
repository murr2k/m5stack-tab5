r"""Generate firmware/overrides/esp_hosted: esp_hosted 3.1.0 plus the
esp-hosted-mcu#259 fix (eh259.patch), used through override_path in
firmware/main/idf_component.yml.

The copy is generated and gitignored; the repo carries only the patch.
firmware/CMakeLists.txt runs this script at every configure, before the
component manager resolves override_path, so a fresh clone needs no manual
step. It does nothing when the copy is current (a stamp file records the
version and the patch hash) and regenerates it when the patch changes.

Source, in order:
  1. the release zip from the Espressif component registry, downloaded once
     into firmware/overrides/ (gitignored) and checked against ZIP_SHA256;
  2. offline fallback: a copy the component manager already unpacked, in
     firmware/managed_components or under IDF_COMPONENT_CACHE_PATH.

usage: python tools/esp_hosted_259/make_override.py
"""
import glob
import hashlib
import io
import os
import re
import shutil
import sys
import urllib.request
import zipfile

VERSION = "3.1.0"
ZIP_NAME = f"espressif__esp_hosted-v{VERSION}.zip"
ZIP_URL = ("https://components-file.espressif.com/components/espressif/esp_hosted/"
           f"{VERSION}/{ZIP_NAME}")
# sha256 of the registry zip (its component_hash is 22b08509494d..., as in
# firmware/dependencies.lock)
ZIP_SHA256 = "6879c4babc9c1b8888dec9a019c497980f660395950cbb0a342f95d1cbc591f0"
FILE = "host/mcu/eh_host_mcu_transport/src/eh_host_mcu_transport_init_event.c"
SKIP = ("docs", "tests", ".component_hash", "CHECKSUMS.json")

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OVR = os.path.join(ROOT, "firmware", "overrides")
DEST = os.path.join(OVR, "esp_hosted")
STAMP = os.path.join(DEST, ".override_stamp")
PATCH = os.path.join(HERE, "eh259.patch")


def log(msg):
    print(f"esp_hosted override: {msg}", flush=True)


def zip_source():
    """Return a ZipFile of the verified registry release, or None."""
    path = os.path.join(OVR, ZIP_NAME)
    data = open(path, "rb").read() if os.path.isfile(path) else None
    if data is None or hashlib.sha256(data).hexdigest() != ZIP_SHA256:
        log(f"downloading {ZIP_URL}")
        try:
            with urllib.request.urlopen(ZIP_URL, timeout=120) as r:
                data = r.read()
        except OSError as e:
            log(f"download failed ({e})")
            return None
        if hashlib.sha256(data).hexdigest() != ZIP_SHA256:
            log("downloaded zip does not match ZIP_SHA256; not using it")
            return None
        os.makedirs(OVR, exist_ok=True)
        open(path, "wb").write(data)
    return zipfile.ZipFile(io.BytesIO(data))


def local_source():
    """Return a directory holding an unpacked esp_hosted VERSION, or None."""
    cands = [os.path.join(ROOT, "firmware", "managed_components", "espressif__esp_hosted")]
    cache = os.environ.get("IDF_COMPONENT_CACHE_PATH")
    if cache:
        cands += glob.glob(os.path.join(cache, "*", f"espressif__esp_hosted_{VERSION}_*"))
    for c in cands:
        y = os.path.join(c, "idf_component.yml")
        if os.path.isfile(y) and re.search(rf"^version:\s*['\"]?{re.escape(VERSION)}['\"]?\s*$",
                                           open(y, encoding="utf-8").read(), re.M):
            return c
    return None


def apply_patch(path, patch):
    """Apply a one-hunk unified diff by context (no external patch tool)."""
    hunk = patch.split("@@", 2)[2].split("\n", 1)[1]
    old = "\n".join(l[1:] for l in hunk.splitlines() if l[:1] in (" ", "-")) + "\n"
    new = "\n".join(l[1:] for l in hunk.splitlines() if l[:1] in (" ", "+")) + "\n"
    s = open(path, encoding="utf-8", newline="").read()
    if "\r\n" in s:
        old, new = old.replace("\n", "\r\n"), new.replace("\n", "\r\n")
    if s.count(old) != 1:
        sys.exit(f"esp_hosted override: patch context not found exactly once in {FILE}")
    open(path, "w", encoding="utf-8", newline="").write(s.replace(old, new))


def main():
    patch = open(PATCH, encoding="utf-8").read()
    stamp = f"{VERSION} {hashlib.sha256(patch.encode()).hexdigest()}\n"
    if os.path.isfile(STAMP) and open(STAMP, encoding="utf-8").read() == stamp:
        return   # current
    tmp = DEST + ".tmp"
    if os.path.isdir(tmp):
        shutil.rmtree(tmp)
    z = zip_source()
    if z is not None:
        members = [m for m in z.namelist() if m.split("/", 1)[0] not in SKIP]
        z.extractall(tmp, members)
        origin = ZIP_NAME
    else:
        src = local_source()
        if src is None:
            sys.exit(f"esp_hosted override: no esp_hosted {VERSION} source (offline, and no "
                     "unpacked copy found)")
        shutil.copytree(src, tmp, ignore=shutil.ignore_patterns(*SKIP))
        origin = src
    apply_patch(os.path.join(tmp, FILE), patch)
    open(os.path.join(tmp, ".override_stamp"), "w", encoding="utf-8").write(stamp)
    # Replace the old copy only once the new one is complete. Remove it only
    # if it carries a stamp or looks like an esp_hosted tree.
    if os.path.isdir(DEST):
        if not (os.path.isfile(STAMP) or os.path.isfile(os.path.join(DEST, "idf_component.yml"))):
            sys.exit(f"esp_hosted override: {DEST} exists but is not a generated copy; "
                     "move it away")
        shutil.rmtree(DEST)
    os.rename(tmp, DEST)
    log(f"generated from {origin} with eh259.patch")


if __name__ == "__main__":
    main()
