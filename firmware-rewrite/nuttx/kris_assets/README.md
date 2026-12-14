# Kris 字模和功能图标

`text.bin` 是 Noto Sans CJK SC Regular 的 20×24、2 位灰度字形；`digits.bin` 是 Bebas Neue 的 36×80 数字、冒号和横杠。二进制直接由汇编 `.incbin` 链接，日常构建不需要下载字体。衍生字模的许可见同目录 OFL 文件。

| 上游文件 | 版权 | 输入 SHA-256 |
|---|---|---|
| [NotoSansCJKsc-Regular.otf](https://github.com/notofonts/noto-cjk/blob/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf) | © 2014–2021 Adobe | `2c76254f6fc379fddfce0a7e84fb5385bb135d3e399294f6eeb6680d0365b74b` |
| [BebasNeue-Regular.ttf](https://github.com/google/fonts/blob/main/ofl/bebasneue/BebasNeue-Regular.ttf) | Copyright 2019 The Bebas Neue Project Authors | `08e4623805102d819f58601e46e345648846075e363b2ceb23313c2d1c83ec73` |

`icons.bin` 是用户指定的 8807 设计稿 `img/cur-apps.png?v=9`、`img/lens-apps-2.png?v=9`、`img/lens-apps-3.png?v=9` 中各个 48×48 的图标掩码，不含菜单布局、焦点框、标签或页面截图。图标不属于上述字体许可。Clawd 的像素网格直接绘制在 `kris_graphics.c`。

重制方法：`python tools/kris_assets.py <Noto OTF> <Bebas TTF> <三张参考 PNG 所在目录>`（需 Pillow）。
