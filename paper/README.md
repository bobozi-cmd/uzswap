# uzswap 中文学术论文（LaTeX 源码）

本目录包含面向 OSDI 风格排版的中文学术论文《用户态压缩内存交换的机制边界与面向大语言模型推理的语义量化分层》的完整 XeLaTeX 源码。

## 目录结构

- `main.tex`：主文档（双栏 A4，`ctexart` + Fandol 字体）
- `references.bib`：BibTeX 参考文献库
- `sections/`：各章节独立源码（`abstract.tex` 至 `conclusion.tex`）
- `figures/`：实验数据矢量/高清图表
- `tables/`：独立表格目录（当前表格已内联于对应章节便于双栏浮动排版）

## 编译方式

```bash
cd paper
latexmk -xelatex main.tex
```

编译产物为 `paper/main.pdf`。
