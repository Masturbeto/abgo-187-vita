#!/usr/bin/env python3
"""Builds the all-in-one APK for the 1.8.7 port.

Input: the "1.8.7 fixed 60 FPS ... Full Assets v.2" APK (its assets/data.save
holds worlds 2-6) and the expansion file main.226.com.rovio.angrybirdsgo.obb.
Output: one APK that the installer unpacks on the first run:

  lib/armeabi-v7a/libABK.so   -> game/lib/armeabi-v7a
  assets/...                  -> game/assets
  assets/files/...            -> files      (worlds 2-6, their sounds and music)
  assets/obb/<obb>            -> data folder

Copy the result to ux0:data/abgo187/abgo187.apk.

usage: make_apk187.py <apk> <obb> <out.apk> --datazip data.zip
       make_apk187.py <apk> <obb> <out.apk> --key <hex> --iv <hex>

data.save is an AES-128-CBC encrypted zip. Give it already decrypted with
--datazip, or give its key and IV (not included here) and it is decrypted with
the `cryptography` module if present, otherwise with PowerShell (.NET).
"""
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile

OBB = "main.226.com.rovio.angrybirdsgo.obb"
STORE = (".mp3", ".wav", ".obb", ".png", ".jpg", ".ogg")
# moved next to the APK's own music, where the game looks first
MUSIC = ("boss_battle", "cobalt", "dlc_1", "rocky_road")


def decrypt(src, dst, KEY, IV):
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        from cryptography.hazmat.primitives import padding
    except ImportError:
        Cipher = None
    if Cipher:
        dec = Cipher(algorithms.AES(KEY), modes.CBC(IV)).decryptor()
        unpad = padding.PKCS7(128).unpadder()
        with open(src, "rb") as f, open(dst, "wb") as o:
            while True:
                b = f.read(1 << 20)
                if not b:
                    break
                o.write(unpad.update(dec.update(b)))
            o.write(unpad.update(dec.finalize()) + unpad.finalize())
        return
    ps = (
        "$a=[Security.Cryptography.Aes]::Create();"
        f"$a.Key=[Convert]::FromBase64String('{__import__('base64').b64encode(KEY).decode()}');"
        f"$a.IV=[Convert]::FromBase64String('{__import__('base64').b64encode(IV).decode()}');"
        "$i=[IO.File]::OpenRead($env:SRC);$o=[IO.File]::Create($env:DST);"
        "$c=New-Object Security.Cryptography.CryptoStream($i,$a.CreateDecryptor(),'Read');"
        "$c.CopyTo($o);$o.Close();$c.Close()"
    )
    env = dict(os.environ, SRC=os.path.abspath(src), DST=os.path.abspath(dst))
    subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True, env=env)


def wanted_file(name):
    if name in ("files/cache_assets.xal", "files/assets.xal_remote"):
        return True
    return name.startswith("files/data/") and not name.endswith("/")


def add(out, name, src, size):
    zi = zipfile.ZipInfo(name, (2020, 1, 1, 0, 0, 0))
    zi.compress_type = zipfile.ZIP_STORED if name.lower().endswith(STORE) else zipfile.ZIP_DEFLATED
    zi.file_size = size
    with out.open(zi, "w") as d:
        shutil.copyfileobj(src, d, 1 << 20)


def main():
    args = sys.argv[1:]
    opt = {}
    for k in ("--datazip", "--key", "--iv"):
        if k in args:
            i = args.index(k)
            opt[k] = args[i + 1]
            del args[i:i + 2]
    datazip = opt.get("--datazip")
    if len(args) != 3 or not (datazip or ("--key" in opt and "--iv" in opt)):
        sys.exit(__doc__)
    apk_path, obb_path, out_path = args
    apk = zipfile.ZipFile(apk_path)
    tmp = None
    if not datazip:
        tmp = tempfile.mkdtemp()
        enc = os.path.join(tmp, "data.save")
        with apk.open("assets/data.save") as s, open(enc, "wb") as d:
            shutil.copyfileobj(s, d, 1 << 20)
        datazip = os.path.join(tmp, "data.zip")
        print("descifrando data.save...")
        decrypt(enc, datazip, bytes.fromhex(opt["--key"]), bytes.fromhex(opt["--iv"]))
        os.remove(enc)
    data = zipfile.ZipFile(datazip)
    names = set()
    with zipfile.ZipFile(out_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as out:
        with apk.open("lib/armeabi-v7a/libABK.so") as s:
            add(out, "lib/armeabi-v7a/libABK.so", s, apk.getinfo("lib/armeabi-v7a/libABK.so").file_size)
        for zi in apk.infolist():
            n = zi.filename
            if not n.startswith("assets/") or n.endswith("/") or n == "assets/data.save":
                continue
            with apk.open(zi) as s:
                add(out, n, s, zi.file_size)
            names.add(n.lower())
        print("APK: %d archivos" % len(names))
        count = 0
        for zi in data.infolist():
            n = zi.filename
            if ".." in n or n.startswith("/") or not wanted_file(n):
                continue
            with data.open(zi) as s:
                add(out, "assets/" + n, s, zi.file_size)
            count += 1
        print("data.save: %d archivos" % count)
        for m in MUSIC:
            src = "files/data/audio/music/mp3s/aby_music_%s.mp3" % m
            dst = "assets/data/audio/music/mp3s/aby_music_%s.mp3" % m
            if src in data.namelist() and dst.lower() not in names:
                with data.open(src) as s:
                    add(out, dst, s, data.getinfo(src).file_size)
        with open(obb_path, "rb") as s:
            add(out, "assets/obb/" + OBB, s, os.path.getsize(obb_path))
    if tmp:
        shutil.rmtree(tmp, ignore_errors=True)
    print("listo: %s (%d MB)" % (out_path, os.path.getsize(out_path) >> 20))


if __name__ == "__main__":
    main()
