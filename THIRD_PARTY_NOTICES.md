# 第三方材料与许可说明（Third-Party Notices）

本仓库主体代码与文档以 `PolyForm Noncommercial License 1.0.0` 发布，详见根目录 `LICENSE`。以下第三方材料除外，各自保留其原始许可。

## 1. ConceptNet 中文 IsA 语料

- **文件**：`brain_saves/corpus_isa.txt`
- **内容**：中文概念上下位（IsA）关系三元组，每行格式为 `概念|上位概念|权重`。
- **来源**：由 ConceptNet 中文数据子集提取整理（原始 CSV 每行附有 `license` 元数据，如 `cc:by-sa/4.0`）。
  - ConceptNet 项目主页：<https://conceptnet.io/>
  - ConceptNet 5.5 数据说明与引用：Speer, R., Chin, J., & Havasi, C. (2017). *ConceptNet 5.5: An Open Multilingual Graph of General Knowledge.* AAAI 2017.
  - 许可说明：<https://creativecommons.org/licenses/by-sa/4.0/>
- **许可**：Creative Commons Attribution-ShareAlike 4.0 International（CC BY-SA 4.0）。该文件不被本仓库的 PolyForm Noncommercial 许可覆盖；再分发或修改该数据时须遵守 CC BY-SA 4.0（署名、注明是否修改、以相同方式共享）。

## 2. 其他

除上述语料外，仓库内其余代码、配置、组件定义与文档未包含已知的第三方受版权保护材料。
