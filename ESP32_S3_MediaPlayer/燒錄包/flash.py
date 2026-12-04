#!/usr/bin/env python3
# =============================================================================
# flash.py — 一鍵燒錄：把同資料夾的 full_flash.bin 燒進 ESP32-S3 播放器板子
#
#   平常不用直接執行這個檔，按兩下「一鍵燒錄.bat」即可。
#   可以連續燒很多塊：一塊燒完，拔掉換下一塊插上，會自動開始。
#
#   需要：Python + pyserial + esptool。這台電腦裝過 PlatformIO 就都有了
#   （一鍵燒錄.bat 會優先使用 PlatformIO 內附的 Python）。
#   沒有 PlatformIO 的電腦：安裝 Python 後執行  pip install esptool
#
#   板子的三種狀態都能處理：
#     1. 已經在執行本專案的韌體 → 自動切到燒錄模式
#     2. 已經在燒錄模式（按住 BOOT 再插 USB）→ 直接燒
#     3. 電腦完全看不到板子 → 提示怎麼手動進燒錄模式
# =============================================================================
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
IMAGE = os.path.join(HERE, "full_flash.bin")
ESP_VID = 0x303A                      # Espressif 的 USB 廠商代號
BAUD = "921600"

try:
    import serial
    import serial.tools.list_ports as list_ports
except ImportError:
    print("這個 Python 沒有 pyserial。請執行：pip install esptool")
    sys.exit(1)


def find_esptool():
    pio = os.path.join(os.path.expanduser("~"), ".platformio", "packages", "tool-esptoolpy", "esptool.py")
    if os.path.exists(pio):
        return [sys.executable, pio]
    try:
        import esptool  # noqa: F401
        return [sys.executable, "-m", "esptool"]
    except ImportError:
        return None


def board_key(p):
    """同一塊板子在「執行韌體」和「燒錄模式」下序號寫法不同（有沒有冒號），統一後當作板子的身分"""
    sn = (p.serial_number or "").replace(":", "").upper()
    return sn or p.device


def in_download_mode(p):
    """燒錄模式（晶片內建的 USB 序列埠）序號帶冒號，例如 A0:85:E3:FB:45:58"""
    return ":" in (p.serial_number or "")


def esp_ports():
    return [p for p in list_ports.comports() if p.vid == ESP_VID]


def find_board(key):
    for p in esp_ports():
        if board_key(p) == key:
            return p
    return None


def touch_1200(port):
    """用 1200 baud 開一下序列埠再關掉：執行中的韌體收到後會重開機進入燒錄模式"""
    try:
        s = serial.Serial()
        s.port = port
        s.baudrate = 1200
        s.dtr = False
        s.open()
        s.close()
    except Exception:
        pass                          # 板子在設定途中就重開機了，會丟例外，屬正常


def enter_download_mode(key):
    """回傳燒錄模式的埠名；切不過去回傳 None"""
    p = find_board(key)
    if p is None:
        return None
    if in_download_mode(p):
        return p.device
    print("    切換到燒錄模式…")
    touch_1200(p.device)
    t0 = time.time()
    while time.time() - t0 < 10:
        time.sleep(0.25)
        q = find_board(key)
        if q is not None and in_download_mode(q):
            time.sleep(0.8)           # 讓 Windows 把新的序列埠準備好
            return q.device
    return None


def run_esptool(esptool, port):
    cmd = esptool + ["--chip", "esp32s3", "--port", port, "--baud", BAUD,
                     "--before", "default_reset", "--after", "hard_reset",
                     "write_flash", "-z", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB",
                     "0x0", IMAGE]
    return subprocess.call(cmd) == 0


def wait_running(key, secs):
    """等板子用新韌體開機，回傳它印出的版本那一行；等不到回傳 None"""
    t0 = time.time()
    told = False
    while time.time() - t0 < secs:
        time.sleep(0.5)
        p = find_board(key)
        if p is None:
            continue
        if in_download_mode(p):
            if not told and time.time() - t0 > 6:
                print("    板子還停在燒錄模式 → 請按一下板子上的 RESET 鍵（或拔掉 USB 再插上）")
                told = True
            continue
        try:
            time.sleep(1.5)
            with serial.Serial(p.device, 115200, timeout=0.3) as s:
                s.reset_input_buffer()
                s.write(b"i")
                buf = b""
                t1 = time.time()
                while time.time() - t1 < 3:
                    buf += s.read(4096)
                    for ln in buf.decode("utf-8", "replace").splitlines():
                        if "韌體版本" in ln:
                            return ln.strip()
        except Exception:
            pass                      # 板子剛好又重開（例如 SD 卡上有更新的韌體），再等一下
    return None


def flash_one(esptool, key):
    p = find_board(key)
    print("\n── 板子 %s（序號 %s）──" % (p.device if p else "?", key))
    port = enter_download_mode(key)
    ok = False
    if port:
        print("    開始燒錄（%s）…" % port)
        ok = run_esptool(esptool, port)
    while not ok:
        print("\n    燒錄沒有成功。請手動讓板子進入燒錄模式：")
        print("      1. 按住板子上的 BOOT 鍵不放")
        print("      2. 按一下 RESET 鍵（或拔掉 USB 再插上）")
        print("      3. 放開 BOOT 鍵")
        ans = input("    做完後按 Enter 再試一次（輸入 s 再按 Enter = 跳過這塊）：").strip().lower()
        if ans == "s":
            return False
        time.sleep(1.0)
        q = find_board(key)
        if q is None:                 # 手動進燒錄模式後序號可能讀不到 → 改找任何一塊在燒錄模式的
            dl = [x for x in esp_ports() if in_download_mode(x)]
            q = dl[0] if dl else None
        if q is None:
            print("    電腦還是看不到板子。換一條「可傳資料」的 USB 線或換一個 USB 孔試試。")
            continue
        ok = run_esptool(esptool, q.device)
    print("    燒錄完成，等板子重新開機…")
    line = wait_running(key, 40)
    if line:
        print("    板子已開機：" + line)
        print("  ✔ 這塊完成")
    else:
        print("  ✔ 已燒錄完成，但沒有收到板子開機後的回應。")
        print("    請按一下 RESET 鍵；螢幕有畫面（或藍色 = 沒有影片檔）就表示正常。")
    return True


def main():
    for st in (sys.stdout, sys.stderr):       # 輸出被導到檔案時，遇到無法顯示的字不要當掉
        try:
            st.reconfigure(errors="replace", line_buffering=True)
        except Exception:
            pass
    print("=" * 60)
    print("  ESP32-S3 圓形螢幕播放器 — 一鍵燒錄")
    print("=" * 60)
    if not os.path.exists(IMAGE):
        print("找不到 full_flash.bin（要和這個檔放在同一個資料夾）。")
        return 1
    ver = os.path.join(HERE, "版本.txt")
    if os.path.exists(ver):
        with open(ver, encoding="utf-8-sig") as f:
            for ln in f.read().splitlines()[:2]:
                print("  " + ln)
    esptool = find_esptool()
    if not esptool:
        print("找不到燒錄程式 esptool。請執行：pip install esptool")
        return 1
    print("\n注意：完整燒錄會把板子上的設定（音量、播放模式、旋轉方向）恢復成預設值。")
    print("      SD 卡裡的影片不受影響。執行期間請不要插其他 ESP32 開發板。")

    once = "--once" in sys.argv     # 只燒目前插著的板子，燒完就結束（不等下一塊）
    done = set()
    first = True
    while True:
        todo = [p for p in esp_ports() if board_key(p) not in done]
        if not todo:
            if first:
                print("\n還沒看到板子。請用 USB 線接上板子。")
                print("（接上後這裡沒有反應 → 按住 BOOT 鍵再插 USB，或按住 BOOT 後按一下 RESET）")
            else:
                print("\n可以拔掉這塊，插上下一塊板子（會自動開始）。全部燒完直接關掉這個視窗。")
            while not todo:
                time.sleep(0.5)
                todo = [p for p in esp_ports() if board_key(p) not in done]
            time.sleep(1.5)           # 剛插上，等 Windows 準備好
        elif first:
            # 一開始就插著的板子先問一聲，避免誤燒
            for p in todo:
                print("\n找到板子：%s（序號 %s，%s）" % (
                    p.device, board_key(p), "燒錄模式" if in_download_mode(p) else "韌體執行中"))
            input("按 Enter 開始燒錄（不想燒就直接關掉這個視窗）：")
        first = False
        for p in todo:
            key = board_key(p)
            if find_board(key) is None:
                continue
            flash_one(esptool, key)
            done.add(key)
        if once:
            return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n已中止。")
