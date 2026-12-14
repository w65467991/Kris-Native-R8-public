# Kris Native R8 使用许可

[项目首页](../README.md) · [许可全文](../LICENSE) · [版权声明](../NOTICE) · [第三方声明](../THIRD_PARTY_NOTICES.md)

## 项目原创部分

**w65467991** 有权许可的 R8 原创代码、文档和配套图示采用 **PolyForm Noncommercial License 1.0.0**。作者保留自己原创部分的商业使用及另行授权权利。其他人若要将这些内容用于收费产品、商业预装、付费固件服务等超出许可范围的用途，须先取得相应权利人的另行授权。

这是一份带非商业限制的源码许可，不符合 OSI 的开源定义。它允许为非商业目的使用、修改和分发，并列明特定个人用途和机构的许可范围。分发时须提供 [LICENSE](../LICENSE) 全文或其中指定的网址，并保留 [NOTICE](../NOTICE) 中所有以 `Required Notice:` 开头的声明。各组件的许可和版权声明也应随相应材料保留。

## 各组件的权利来源

| 组件 | 许可范围及依据 |
| --- | --- |
| 继承自 Turbo IO 的材料 | [原始声明](../NOTICE) 与 [第三方清单](../THIRD_PARTY_NOTICES.md) 保留其非商业条款和此前授出的 MIT 权利。清单也记录了历史发行包的组件，实际组成请以当前文件树为准 |
| 手机投屏模块 | `app_lens`、`app_picture`、`app_motion`、`app_fields` 等沿用的 Glassly 代码保留 Tetramo 的 MIT 声明。见 [文件头](../firmware-rewrite/nuttx/app_lens.h) 和 [许可全文](../THIRD_PARTY_NOTICES.md) |
| 模拟器 | [RayNeo-emulator 的 MIT 许可](../RayNeo-emulator/LICENSE) |
| 音频编码器 | `audio_opus.c` 所含 libopus 代码遵循文件开头的 [BSD 三条款声明](../firmware-rewrite/bsp/audio_opus.c)。[生成工具](../firmware-rewrite/bsp/audio_opus.py) 记录了来源 |
| 字模与图标 | [字模来源](../firmware-rewrite/nuttx/kris_assets/README.md)、[Noto OFL](../firmware-rewrite/nuttx/kris_assets/OFL-Noto.txt) 与 [Bebas Neue OFL](../firmware-rewrite/nuttx/kris_assets/OFL-Bebas.txt)。图标的权利范围与字体分开 |
| NuttX、原厂无线电程序、DSP 镜像和算法库 | 构建或运行时使用的外部组件按各自授权处理。[R8 设计约定](R8-CONTRACT.md) 说明了源码与二进制的边界 |

## 商业使用前

先区分自有代码与上游依赖。**即使是本仓库所有者，商用包含 Turbo IO 非商业材料或原厂组件的完整固件时，也需要独立的权利依据。** 编译成功、能从设备读取资源或有权访问仓库，都不会自动产生再分发或商用许可。

已有的 MIT 等授权在其原有范围内继续有效。有关作者原创部分的商业许可，请联系 [@w65467991](https://github.com/w65467991)，注明提交号、涉及模块和用途。
