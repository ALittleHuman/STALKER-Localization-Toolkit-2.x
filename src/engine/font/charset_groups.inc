// 本文件由 tools/gen_font_templates.py 生成，请勿手改。
// 数据源：参照实现 font_pack/font_pack.py（sha256 733da57b5a4873aed1de829928ade4a2372004afed87766c575ac94a416cd315）
//
// 字符集分组字面量：手抄错一个字符会产生重复字形且没有报错。

// ASCII 与俄语基础字符
static const char* const kAsciiChars =
    " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~АаБ"
    "бВвГгДдЕеЁёЖжЗзИиЙйКкЛлМмНнОоПпРрСсТтУуФфХхЦцЧчШшЩщъЫыьЭэЮюЯя";

// 完整西里尔块（U+0410..U+04FF 连续）
static const uint32_t kCyrillicBlockFrom = 0x0410u;
static const uint32_t kCyrillicBlockTo = 0x04FFu;

// ANSI 桥接：这些字节会映射到对应槽位
static const char* const kAnsiBridge = "ЁЄІЇёєіїҐґ—№";

// 原版 Char.txt 编码缺陷丢失的生僻汉字
static const char* const kFontgenExtra = "屑懈挟衼袗袘袙袚袛袝袞袟袠袡袣袥袦袧袨袩袪褉褋褌褍褎褏褑褔褕褖褗褘褜褝褞褟褢";

// 原版 CharAdder 编码缺陷丢失的西里尔字符
// 仅在 full_cyrillic=False 时剔除，默认保留
static const char* const kLostCyrillic = "ГЙФХЦЧШЩЭЮбвгдежзийклмнопрстуфхцчшщъыьэю";
