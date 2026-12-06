// 本文件由 tools/gen_theme_tables.py 按 AST 生成，请勿手改。
// 数据源 sha256 60810e54b8a65ec10b2c6f73fa5f3c309af6185870a8228247e4f82f1211136b
//
// 真值来源是参照实现的 THEMES 与 _FONTS，本文件由生成器产出，请勿手改。

// 颜色角色（保持参照表顺序，共 18 个）
static const char* const kThemeRoles[18] = {
    "bg", "surface", "surface2", "border", "accent", "accent_hover",
    "text", "text_dim", "text_bright", "green", "red", "yellow",
    "orange", "entry_bg", "selected", "scroll_border", "sash", "sash_light",
};

// dark 模式
static const char* const kThemeDark[18] = {
    "#1b1d23", "#22252c", "#2b2f38", "#363b46", "#4c8dff", "#6ba0ff",
    "#d6d9e0", "#8b919e", "#f0f2f6", "#5cc08d", "#e5686d", "#d9b45b",
    "#d98d5b", "#161920", "#2b4a7d", "#2f333d", "#2f333d", "#4c8dff",
};

// light 模式
static const char* const kThemeLight[18] = {
    "#f6f7f9", "#ffffff", "#eef0f4", "#d3d7de", "#2f6fe4", "#4a86f0",
    "#2c3038", "#6b7280", "#14171c", "#1f8a5f", "#cf4444", "#9a7b12",
    "#b5651d", "#ffffff", "#d6e4ff", "#cfd4dc", "#d3d7de", "#2f6fe4",
};

// 会同时改变控件底色的角色
static const char* const kBgRoles[5] = {"bg", "surface", "surface2", "entry_bg", "selected"};

// 字体角色：(family, size[, bold])
// 结构体名避开公开头中的 core::ThemeFontSpec，防止符号不明确
struct ThemeFontRow {
    const char* role;
    const char* family;
    int size;
    int bold;
};

static const ThemeFontRow kThemeFonts[6] = {
    {"font", "Segoe UI", 12, 0},
    {"font_sm", "Segoe UI", 11, 0},
    {"font_mono", "Consolas", 11, 0},
    {"font_title", "Segoe UI", 14, 1},
    {"font_header", "Segoe UI", 12, 1},
    {"font_stats", "Segoe UI", 20, 1},
};
