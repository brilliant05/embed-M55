#!/usr/bin/env python3
# -*- coding: utf-8 -*-
import re
import sys

UI_SYMBOLS = (
    "初始化中连接正在使用手机或电脑连接热点已保存的WiFi密码"
    "唤醒我在，请说失败稍后再试聆听中就绪休眠等待"
    "重新仍在小智请重试待命中说话检查网络并重试充电"
    "求助需要帮助姓名紧急电话未配置救命帮取消解除停止关闭"
    "SSID IP RT-Thread-AP []%:."
    "Retrying"
)

PATHS = [
    "applications/xiaozhi/ui/xiaozhi_ui.c",
    "applications/xiaozhi/xiaozhi.cpp",
    "applications/xiaozhi/sos_service.cpp",
    "applications/xiaozhi/webnet/webnet_wifi.c",
    "applications/xiaozhi/adc/adc.c",
]


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."
    chars = set()
    literals = []
    for rel in PATHS:
        text = open(root + "/" + rel, encoding="utf-8").read()
        for m in re.finditer(r'"([^"\\]|\\.)*"', text):
            s = m.group()[1:-1]
            if any(ord(c) > 127 for c in s):
                literals.append((rel, s))
                chars.update(c for c in s if ord(c) > 127)

    missing = sorted(ch for ch in chars if ch not in UI_SYMBOLS)
    print("CJK in string literals:", len(chars))
    print("Missing from UI_SYMBOLS:", missing)
    for ch in missing:
        print("  U+%04X %s" % (ord(ch), ch))
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
