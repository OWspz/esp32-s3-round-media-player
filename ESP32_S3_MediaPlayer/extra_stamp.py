# extra_stamp.py — 產生韌體版本時間（src/build_stamp.h）
#   SD 卡更新靠它判斷新舊：卡上的 firmware.bin 比板子上的新才更新（見 src/sd_update.h）。
#   版本時間 = 原始碼（src/、include/、platformio.ini、partitions.csv）最後修改的時間，
#   所以沒改程式重新編譯，版本不會變；改了任何一個檔案，版本就變新。
Import("env")
import os
import time

proj = env.subst("$PROJECT_DIR")
out = os.path.join(proj, "src", "build_stamp.h")

newest = 0.0
for sub in ("src", "include"):
    for root, _dirs, files in os.walk(os.path.join(proj, sub)):
        for fn in files:
            p = os.path.join(root, fn)
            if os.path.abspath(p) == os.path.abspath(out):
                continue
            newest = max(newest, os.path.getmtime(p))
for fn in ("platformio.ini", "partitions.csv"):
    p = os.path.join(proj, fn)
    if os.path.exists(p):
        newest = max(newest, os.path.getmtime(p))

stamp = time.strftime("%Y%m%d%H%M%S", time.localtime(newest))
text = ("// 由 extra_stamp.py 在編譯前自動產生，請勿手動修改\n"
        "// 韌體版本時間 = 原始碼最後修改時間（年月日時分秒）\n"
        "#pragma once\n"
        '#define FW_BUILD_STAMP_STR "%s"\n' % stamp)
old = ""
if os.path.exists(out):
    with open(out, "r", encoding="utf-8") as f:
        old = f.read()
if old != text:
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
print("Firmware build stamp: %s" % stamp)
