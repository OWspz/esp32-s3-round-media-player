# extra_post.py — 連結後處理
#
# 1. 移除連結器的 -Map 選項
#    專案路徑含中文（程式 / 螢幕）。連結指令變長時 PlatformIO 會改用回應檔（@file），
#    回應檔裡的中文路徑編碼錯亂 → ld 無法開啟 firmware.map → 連結失敗。
#    map 檔只是除錯參考，不需要。
#
# 2. 編譯出 firmware.bin 之後，自動更新「燒錄包」資料夾（tools/make_flash_package.py）。
#    整理失敗不影響編譯結果，只會印出一行提示。
Import("env")
import os
import subprocess


def _strip_map(flags):
    return [f for f in flags if "-Map" not in str(f) and "--cref" not in str(f)]


env.Replace(LINKFLAGS=_strip_map(env.get("LINKFLAGS", [])))


def _make_package(source, target, env):
    script = os.path.join(env.subst("$PROJECT_DIR"), "tools", "make_flash_package.py")
    try:
        r = subprocess.run([env.subst("$PYTHONEXE"), script], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           env=dict(os.environ, PYTHONIOENCODING="utf-8"))
        out = r.stdout.decode("utf-8", "replace").strip().splitlines()
        last = out[-1] if out else ""
        # 只印 ASCII，避免主控台編碼問題
        print(last.encode("ascii", "replace").decode() if r.returncode == 0 else "Flash package NOT updated (see tools/make_flash_package.py)")
    except Exception as e:  # noqa: BLE001
        print("Flash package NOT updated: %r" % (e,))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", _make_package)
