# MacrohardCompiler 答辩 PPT

## 重建

在仓库根目录执行：

```sh
/Users/tmy_sam/.cache/codex-runtimes/codex-primary-runtime/dependencies/node/bin/node \
  docs/presentation/build_defense_deck.mjs
```

脚本会在当前目录生成：

- `答辩PPT_MacrohardCompiler.pptx`：可编辑 PowerPoint；
- `rendered/slide-01.png` …：逐页渲染预览；
- `rendered/slide-XX.layout.json`：Artifact Tool 版式检查数据；
- `rendered/deck-montage.webp`：整套缩略图。

## 内容结构

1. 项目结论与编译器整体流程；
2. O1 pass 的“建立事实 → 消费事实”组织方式；
3. 历史记录筛出的三个重点优化：不动点循环折叠、分段仿射 floor-sum、区间 DP 分块 wavefront；
4. Cortex-A53 特性，以及针对顺序双发射、缓存、NEON 和多核同步的后端策略；
5. 正确性、回退路径与回归验证。

所有页面的内容和来源均写在 `build_defense_deck.mjs` 与 `source-notes.txt` 中，后续修改后可直接重新运行脚本。
