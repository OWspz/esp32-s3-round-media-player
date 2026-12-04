#!/usr/bin/env python3
# =============================================================================
# make_flash_package.py — 把最新編譯結果整理成「燒錄包」
#
#   每次編譯成功後會自動執行（見 extra_post.py），也可以手動執行：
#       python tools/make_flash_package.py
#
#   產生（放在專案的「燒錄包」資料夾）：
#       full_flash.bin   完整韌體：開機程式 + 分割表 + 開機區選擇 + 主程式合併成一個檔，
#                        從位址 0 燒進去。新板子第一次安裝用（一鍵燒錄.bat 會用它）。
#       firmware.bin     只有主程式。放到 SD 卡最外層，已裝過本韌體的板子開機就會自動更新。
#       版本.txt         這一包的版本時間與識別碼
#   燒錄參數要和 platformio.ini 一致（QIO 啟動、80MHz、16MB flash）。
# =============================================================================
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.normpath(os.path.join(HERE, ".."))
BUILD = os.path.join(PROJ, ".pio", "build", "esp32s3_media")
OUT = os.path.join(PROJ, "燒錄包")
PIO = os.path.join(os.path.expanduser("~"), ".platformio", "packages")
ESPTOOL = os.path.join(PIO, "tool-esptoolpy", "esptool.py")
BOOT_APP0 = os.path.join(PIO, "framework-arduinoespressif32", "tools", "partitions", "boot_app0.bin")


def main():
    parts = [
        ("0x0", os.path.join(BUILD, "bootloader.bin")),
        ("0x8000", os.path.join(BUILD, "partitions.bin")),
        ("0xe000", BOOT_APP0),
        ("0x10000", os.path.join(BUILD, "firmware.bin")),
    ]
    for _, p in parts:
        if not os.path.exists(p):
            print("找不到 %s，請先編譯（pio run）" % p)
            return 1
    os.makedirs(OUT, exist_ok=True)
    full = os.path.join(OUT, "full_flash.bin")
    cmd = [sys.executable, ESPTOOL, "--chip", "esp32s3", "merge_bin", "-o", full,
           "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB"]
    for off, p in parts:
        cmd += [off, p]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        print(r.stdout.decode("utf-8", "replace"))
        return r.returncode
    fw = os.path.join(OUT, "firmware.bin")
    shutil.copyfile(parts[3][1], fw)

    data = open(fw, "rb").read()
    m = re.search(rb"FWSTAMP=(\d{14})", data)
    s = m.group(1).decode() if m else ""
    stamp = "%s-%s-%s %s:%s:%s" % (s[0:4], s[4:6], s[6:8], s[8:10], s[10:12], s[12:14]) if s else "不明"
    fid = data[-32:-28].hex()
    with open(os.path.join(OUT, "版本.txt"), "w", encoding="utf-8-sig", newline="\r\n") as f:
        f.write("韌體版本：%s\n" % stamp)
        f.write("識別碼：  %s\n" % fid)
        f.write("（板子開機時序列埠會印出同樣的版本與識別碼，可以用來確認燒進去的是這一版）\n\n")
        f.write("full_flash.bin  %d bytes   完整韌體，USB 燒錄用（一鍵燒錄.bat）\n" % os.path.getsize(full))
        f.write("firmware.bin    %d bytes   SD 卡更新用（放到 SD 卡最外層）\n" % os.path.getsize(fw))
        f.write("整理時間：%s\n" % time.strftime("%Y-%m-%d %H:%M:%S"))
    print("Flash package updated: version %s id %s" % (s or "?", fid))
    return 0


if __name__ == "__main__":
    sys.exit(main())
