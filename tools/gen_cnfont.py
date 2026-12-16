"""
生成 16x16 中文字模表（app/inc/cnfont.h）。

用法：
    python tools/gen_cnfont.py

说明：
- 字模来源：Windows 自带 simhei.ttf（黑体），16px 点阵在单色 OLED 上笔画最清晰。
- 字模格式：每个汉字 32 字节，按行存放，每行 2 字节（16 列），高位在左。
  data[row * 2 + col // 8] 的第 (7 - col % 8) 位为 1 表示该点亮。
- 想增加汉字，只要往 CHARSET 里加字再重跑脚本即可。
"""

import os

from PIL import Image, ImageDraw, ImageFont

FONT_PATH = r"C:\Windows\Fonts\simhei.ttf"
FONT_SIZE = 16
OUTPUT = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "app", "inc", "cnfont.h",
)

# 界面固定文案 + 播报/通知类消息的高频汉字。
# 固件 APP 分区只有 284KB，全量国标字库塞不下，因此内置这份高频字表；
# 缺字时屏幕会画空心方框并在日志打印 "[M1] glyph missing: xxx"，把缺的字加进来重跑即可。
CHARSET = (
    "云播报屏等级联网消息"                      # 界面
    "通知公告重要紧急一般提醒请准时参加活动安排取消"              # 通知
    "年月日号点分秒星期上午下午今晚明天昨本周下周百千万半刻之间前后开始结束截止"      # 时间
    "学校学院班级学生老师同学教室教学实验楼图书馆食堂宿舍操场办公室会议室报告厅门口大门"  # 校园
    "课程上下来考试补成绩及格作业论文"                        # 学习
    "勿禁止必须需要可以不得允许携带带好准备材料文件证件身份证饭卡水杯笔记"         # 要求
    "集合出发到达离开返回领取缴费办理登记签到退排队保持安静秩序注意安全用电防火"      # 行动
    "成功失败正常异常错误等待处理完成进行未已开通关闭在线离线连接断开重连服务数据信息"   # 状态
    "设备注册心跳服务器网络信号强度音量"                        # 设备
    "的是不了在有和人我他她这那个多少要对会能去想来看说做过给让"          # 虚词
    "元次位名件条项份张"                                  # 单位
    "八折仅限立即停促销价优惠中"                            # 演示/促销类常见字
    "，。、；：？！（）"                                  # 标点
)


def unique_chars(text):
    seen = []
    for ch in text:
        if ch not in seen:
            seen.append(ch)
    return seen


def render_glyph(ch, font):
    img = Image.new("L", (16, 16), 0)
    draw = ImageDraw.Draw(img)
    left, top, right, bottom = draw.textbbox((0, 0), ch, font=font)
    width = right - left
    height = bottom - top
    pos_x = (16 - width) // 2 - left
    pos_y = (16 - height) // 2 - top
    draw.text((pos_x, pos_y), ch, font=font, fill=255)
    return img


def to_bytes(img):
    data = bytearray(32)
    pixels = img.load()
    for row in range(16):
        for col in range(16):
            if pixels[col, row] > 127:
                data[row * 2 + col // 8] |= 1 << (7 - col % 8)
    return data


def main():
    chars = unique_chars(CHARSET)
    font = ImageFont.truetype(FONT_PATH, FONT_SIZE)

    lines = [
        "/*",
        " * 本文件由 tools/gen_cnfont.py 自动生成，请勿手工修改。",
        " * 字模：simhei.ttf 16px，16x16 点阵，每字符 32 字节。",
        " * 每个字符字节序：data[row * 2 + col / 8]，bit (7 - col % 8) 为 1 表示点亮。",
        " */",
        "",
        "#ifndef __CNFONT_H__",
        "#define __CNFONT_H__",
        "",
        "#include <stdint.h>",
        "",
        "typedef struct {",
        "    const char *utf8;",
        "    uint8_t data[32];",
        "} cn_glyph_t;",
        "",
        "#define CN_FONT_WIDTH   16",
        "#define CN_FONT_HEIGHT  16",
        "",
        "static const cn_glyph_t s_cn_font[] = {",
    ]

    preview = Image.new("L", (16 * len(chars), 16), 0)

    for index, ch in enumerate(chars):
        img = render_glyph(ch, font)
        preview.paste(img, (16 * index, 0))
        data = to_bytes(img)
        body = ", ".join("0x%02X" % b for b in data[:16])
        body2 = ", ".join("0x%02X" % b for b in data[16:])
        lines.append('    {"%s", {%s,' % (ch, body))
        lines.append("        %s}}," % body2)

    lines += [
        "};",
        "",
        "#define CN_FONT_COUNT  ((int)(sizeof(s_cn_font) / sizeof(s_cn_font[0])))",
        "",
        "#endif /* __CNFONT_H__ */",
        "",
    ]

    with open(OUTPUT, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))

    preview_path = os.path.join(
        os.environ.get("TEMP", "."), "cnfont_preview.png")
    preview.resize((16 * len(chars) * 4, 64), Image.NEAREST).save(preview_path)

    print("chars=%d" % len(chars))
    print("header=%s" % os.path.abspath(OUTPUT))
    print("preview=%s" % os.path.abspath(preview_path))


if __name__ == "__main__":
    main()
