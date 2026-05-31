#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# Generate compact LVGL bitmap fonts for XiaoZhi fixed UI strings.

import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "applications", "xiaozhi", "ui")
FONT_PATH = os.environ.get("XIAOZHI_UI_FONT_TTF", r"C:\Windows\Fonts\simhei.ttf")

UI_SYMBOLS = (
    "初始化中连接正在使用手机或电脑连接热点已保存的WiFi密码"
    "唤醒我在，请说失败稍后再试聆听中就绪休眠等待"
    "重新仍在小智请重试待命中说话检查网络并重试充电"
    "求助需要帮助姓名紧急电话未配置救命帮取消解除停止关闭"
    "SSID IP RT-Thread-AP []%:."
    "Retrying"
)

SIZES = (
    (22, "xiaozhi_ui_font_22"),
    (28, "xiaozhi_ui_font_28"),
    (36, "xiaozhi_ui_font_36"),
)


def main():
    if not os.path.isfile(FONT_PATH):
        print("Font not found:", FONT_PATH, file=sys.stderr)
        return 1

    os.makedirs(OUT_DIR, exist_ok=True)

    npx = shutil.which("npx") or shutil.which("npx.cmd")
    if not npx:
        npx = r"D:\Program Files\nodejs\npx.cmd"
    if not os.path.isfile(npx):
        print("npx not found", file=sys.stderr)
        return 1

    for size, name in SIZES:
        out_c = os.path.join(OUT_DIR, name + ".c")
        cmd = [
            npx, "--yes", "lv_font_conv",
            "--font", FONT_PATH,
            "--size", str(size),
            "--bpp", "4",
            "--format", "lvgl",
            "--no-compress",
            "--force-fast-kern-format",
            "-o", out_c,
            "--symbols", UI_SYMBOLS,
            "-r", "0x20-0x7E",
        ]
        print("Running:", " ".join(cmd))
        subprocess.check_call(cmd, cwd=ROOT)

        with open(out_c, "r", encoding="utf-8") as f:
            body = f.read()
        if "#ifndef LV_LVGL_H_INCLUDE_SIMPLE" not in body.split("lvgl", 1)[0]:
            body = body.replace(
                "#ifdef LV_LVGL_H_INCLUDE_SIMPLE",
                "#ifndef LV_LVGL_H_INCLUDE_SIMPLE\n#define LV_LVGL_H_INCLUDE_SIMPLE\n#endif\n\n#ifdef LV_LVGL_H_INCLUDE_SIMPLE",
                1,
            )
        if ".bitmap_format = 0," not in body:
            print("WARN: expected plain bitmap_format=0 in", out_c, file=sys.stderr)
        with open(out_c, "w", encoding="utf-8", newline="\n") as f:
            f.write(body)

    header = """#ifndef __XIAOZHI_UI_FONT_H__
#define __XIAOZHI_UI_FONT_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

LV_FONT_DECLARE(xiaozhi_ui_font_22)
LV_FONT_DECLARE(xiaozhi_ui_font_28)
LV_FONT_DECLARE(xiaozhi_ui_font_36)

#ifdef __cplusplus
}
#endif

#endif /* __XIAOZHI_UI_FONT_H__ */
"""
    with open(os.path.join(OUT_DIR, "xiaozhi_ui_font.h"), "w", encoding="utf-8") as f:
        f.write(header)

    print("Done. Output:", OUT_DIR)
    return 0


if __name__ == "__main__":
    sys.exit(main())
