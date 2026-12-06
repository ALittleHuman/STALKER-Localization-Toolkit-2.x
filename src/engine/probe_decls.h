#pragma once
// xrkit::engine —— **模块在编**的探针声明（`src/engine` 内部用，不进公共头）。
//
// 用于让模块计数反映实际链接进二进制的模块，而不是固定字面量。
//
// 口径（与 `third_party_probe.h` 的 `probe_third_party()` 同款）：
//   · 每个模块在自己的**翻译单元**里定义一个 `probe_<模块>()`，返回**本模块内定义的**
//     一个常量（不复用别的模块的符号）—— 函数能链上就说明该模块真在二进制里；
//   · `engine.cpp` 的模块表逐个调它们 ⇒ `module_count()` 是"真链上的那些"，
//     不是清单里写了几个。
//   · **名字与函数一一对应**：加模块 = 在这里加一行声明 + 实现里加一行定义 + 进模块表，
//     三处都少不掉（少一处就链接失败，不是静默少报）。
namespace xrkit::engine {

const char* probe_fs();
const char* probe_text();
const char* probe_xml();
const char* probe_video();
const char* probe_font();
const char* probe_plugin();

}  // namespace xrkit::engine
