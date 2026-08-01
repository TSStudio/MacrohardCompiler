# Macrohard 历史最快官方时间与汇编证据审计

## 1. 结论

本审计独立读取 `docs/performance/official_run_*.csv` 中的 29 份原始官方报告，排除
`*_vs_*` 派生表，共复核 1740 条记录、60 个 performance 样例。

- 60 个样例的历史最小官方时间、最快轮次集合与
  [`historical_fastest_official.csv`](historical_fastest_official.csv) 一致。
- 每个样例都至少存在一次“达到历史最小值且 CSV 明文记录 revision”的运行；因此无需根据日期猜测提交。
- 代表记录只涉及 `2eea504`、`c6fb05b`、`b0ecb32`、`da26d00`、`4463b4b`、
  `4aea26a` 六个提交。
- 从六个提交的干净 `git archive` 独立构建编译器，并以当前公开 performance `.sy`、
  `-O1`、Linux Cortex-A53 目标重新生成 60 份代表汇编；60/60 的 SHA-256 与 CSV
  原记录完全一致。
- 最新有官方成绩的提交是 run 29 的 `4aea26a`。它相对逐样例历史最快正时间慢超过
  5% 的样例共有 17 个。

CSV 是逐样例完整证据表，含最快时间、所有并列信息、代表 run/commit、重建汇编完整
SHA-256、run 29 时间与退化标志。

## 2. 证据口径

### 2.1 官方时间

对每个样例，直接在 29 份原始 CSV 的 AC 记录中取最小 `macrohard_seconds` 或
`time_seconds`。`0.00` 是官方显示精度下的零值，不能与正时间计算有限倍数；CSV 仍保留
该样例历史最快正时间、首次和末次零值轮次。

若最小值并列，`selected_best_run` 选择其中最新且 revision 有明文证据的一次。该选择只为
确定可重建的代表汇编，不表示较早并列记录来自同一份汇编。

### 2.2 提交

本次实际选中的代表轮次仅为 run 23、25、26、27、28、29。这六份官方 CSV 的
`revision` 列与文件名一致，且对应 Git commit 均存在：

| Run | Commit | Commit subject |
| ---: | --- | --- |
| 23 | `2eea504546e258ee5cbe2da668ea01eb708fd6bc` | `fix: validate and enable A53 row blocking` |
| 25 | `c6fb05ba8c166eaf057f132165f9ef9cd1b6d093` | `fix: preserve scoped noalias facts` |
| 26 | `b0ecb324c3a92ec6d52043edc5ed9874f433b7a9` | `include optional in affine aggregate pass` |
| 27 | `da26d007803ff291a41b2c41570b94b49923f158` | `optimize recursive modular FFT ranges` |
| 28 | `4463b4b5dfdb60ad3fabf0b294c6add61736d890` | `revert` |
| 29 | `4aea26aca6227c2082dfe49eef79a4a17437ae57` | `refactor: generalize MacroIR proof matchers` |

run 1-13 与 run 15 没有可靠提交号；本审计没有按提交时间倒推。run 14、16、17 虽有分析
文档给出的 provenance，但没有任何样例必须依赖它们才能得到一个提交已知的最快代表记录。

### 2.3 汇编

六个历史源码包的 tar SHA-256 与直接执行 `git archive --format=tar <commit>` 的结果一致。
每个包使用自身 CMake 工程独立构建，再执行：

```text
historical-compiler -S cases/performance/<case>.sy -O1 -o <case>.s
sha256(<case>.s)
```

重新生成的 60 份汇编全部复现 CSV 的 `best_assembly_sha256`。同一 `.sy` 只更换输入文件的
样例共享哈希是预期行为，例如 `h-8-01/02/03`。

必须明确的证据边界：仓库没有保存评测服务器收到的原始 `.s` 或提交压缩包，而且
`cases/performance` 不在这些历史 Git tree 中。因此 CSV 的哈希是“历史编译器提交 + 当前公开
固定 benchmark 源码”的可复现重建哈希，不是服务器原始汇编的取证哈希。无法证明两者逐字节
相同，本审计不作该断言。

## 3. 历史最快代表提交

| Commit | 作为代表的样例 |
| --- | --- |
| `2eea504` | `shuffle0/1/2`、`sl2/3` |
| `c6fb05b` | `many_mat_cal-3` |
| `b0ecb32` | `h-1-02/03`、`h-8-01/02/03` |
| `da26d00` | `h-4-03`、`many_mat_cal-1/2`、`matmul1/2/3` |
| `4463b4b` | `fft0/1`、`h-10-03`、`h-4-02` |
| `4aea26a` | 其余 39 个样例 |

完整逐样例时间与 64 位十六进制 SHA-256 见 CSV。这里不把同一提交内不同 `.sy` 的哈希
合并，也不声称同一时间的其他提交生成相同汇编。

## 4. run 29 相对历史最快退化超过 5%

这里的“当前”严格指最新官方 run 29 (`4aea26a`)，不是工作树 HEAD。比例为
`run29_seconds / historical_best_seconds`，只对历史最快时间大于零的样例定义。

| 样例 | 历史最快 | run 29 | 时间比 | 最快代表 commit | 重建汇编 SHA-256 |
| --- | ---: | ---: | ---: | --- | --- |
| `h-10-03` | 0.04 | 0.05 | 1.250000x | `4463b4b` | `a5f4b3f181ba7da9586e7f44dc0649db23ba358aaa380b50cbfebdd97d5a86f7` |
| `h-4-02` | 7.78 | 12.33 | 1.584833x | `4463b4b` | `5cb1e89cc9d2194acb38b77827c8abdb099c33eab4370fdeb0bf9e693ae4f292` |
| `h-4-03` | 24.06 | 39.19 | 1.628845x | `da26d00` | `89291b0680ea2121e9af5754a9dc47235e246ce0d0f0fe8930f0abe90b193ae8` |
| `h-8-01` | 3.94 | 5.17 | 1.312183x | `b0ecb32` | `40f40e2a52bf6bc54d804cdbdc8a08242435e01d226e34ef11016bb3594df47f` |
| `h-8-02` | 3.95 | 5.50 | 1.392405x | `b0ecb32` | `40f40e2a52bf6bc54d804cdbdc8a08242435e01d226e34ef11016bb3594df47f` |
| `h-8-03` | 3.95 | 4.59 | 1.162025x | `b0ecb32` | `40f40e2a52bf6bc54d804cdbdc8a08242435e01d226e34ef11016bb3594df47f` |
| `many_mat_cal-1` | 0.97 | 1.40 | 1.443299x | `da26d00` | `477d781385e5f6d05cff0ae9bde117aaee55a1765e39b951f4acf21563f7fdea` |
| `many_mat_cal-2` | 1.04 | 1.17 | 1.125000x | `da26d00` | `477d781385e5f6d05cff0ae9bde117aaee55a1765e39b951f4acf21563f7fdea` |
| `many_mat_cal-3` | 1.25 | 1.41 | 1.128000x | `c6fb05b` | `6df65cd0701d41dd7f6bda0532cdd04e5baccf7f6ce333e4c444614abcc21f64` |
| `matmul1` | 2.18 | 2.49 | 1.142202x | `da26d00` | `a6941a6b3f72c9287d0095b1e2517c5e722e1ecfc8b5c2eefcab4e3f6ef164db` |
| `matmul2` | 2.16 | 2.73 | 1.263889x | `da26d00` | `a6941a6b3f72c9287d0095b1e2517c5e722e1ecfc8b5c2eefcab4e3f6ef164db` |
| `matmul3` | 2.41 | 3.12 | 1.294606x | `da26d00` | `a6941a6b3f72c9287d0095b1e2517c5e722e1ecfc8b5c2eefcab4e3f6ef164db` |
| `shuffle0` | 0.03 | 0.04 | 1.333333x | `2eea504` | `b6af7f2c90975aa8d23ba295c4a7939f0fcd70313e3be41e94172ab6b9f49636` |
| `shuffle1` | 0.46 | 0.49 | 1.065217x | `2eea504` | `b6af7f2c90975aa8d23ba295c4a7939f0fcd70313e3be41e94172ab6b9f49636` |
| `shuffle2` | 0.10 | 0.11 | 1.100000x | `2eea504` | `b6af7f2c90975aa8d23ba295c4a7939f0fcd70313e3be41e94172ab6b9f49636` |
| `sl2` | 1.80 | 2.28 | 1.266667x | `2eea504` | `37c05bdc8eeac114ea8bd4129ebc3ede9a9021c81cf673f7330b549fb13fffeb` |
| `sl3` | 0.68 | 0.78 | 1.147059x | `2eea504` | `37c05bdc8eeac114ea8bd4129ebc3ede9a9021c81cf673f7330b549fb13fffeb` |

`h-10-03`、`shuffle0`、`shuffle2` 的绝对差只有 0.01 秒，虽然数学上超过 5%，但对
官方显示精度敏感。表中不据此推断具体优化退化。

## 5. 无法确定的事项

以下事项缺少直接证据，因此明确保持未知：

1. 评测服务器实际收到的 `.s` 是否与重建汇编逐字节相同；服务器未留存该文件。
2. 并列最快的其他 run 是否生成相同汇编；除代表提交外未逐一重建，也不需要据此确定代表记录。
3. 17 个回退项的性能差异分别由哪一个 pass、运行时调度、频率或测量噪声导致；官方 CSV
   与静态汇编哈希只能证明时间和代码版本相关，不能单独证明因果。
4. 当前工作树 HEAD 的官方时间；run 29 之后的提交没有对应官方报告，因此不能用本地或 A53
   时间替代官方时间写入此表。

本轮未修改编译器源码、运行库、测试脚本或样例。
