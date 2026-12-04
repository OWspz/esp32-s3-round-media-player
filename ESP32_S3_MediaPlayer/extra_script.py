# extra_script.py — 在 PlatformIO build 中将 include/ 加入所有 CPPPATH（含 libdeps）
#  同時修正 SD_MMC <-- FS.h 找不到的問題（SD_MMC 在獨立 context 編譯時找不到 FS 路徑）
Import("env")
import os

project_include = os.path.join(env.subst("$PROJECT_DIR"), "include")

# Arduino ESP32 框架內建函式庫路徑 — 讓 SD_MMC / FS 相互找到對方的 header
framework_dir = env.subst("$FRAMEWORK_DIR")
arduino_lib_dirs = [
    os.path.join(framework_dir, "libraries", "FS",     "src"),
    os.path.join(framework_dir, "libraries", "SD",     "src"),
    os.path.join(framework_dir, "libraries", "SD_MMC", "src"),
]

extra_paths = [project_include] + [p for p in arduino_lib_dirs if os.path.isdir(p)]

# 加到主要建置環境（影響 libdeps）
env.Append(CPPPATH=extra_paths)

# 加到 projenv（影響 src/）
try:
    Import("projenv")
    projenv.Append(CPPPATH=extra_paths)
except Exception:
    pass
