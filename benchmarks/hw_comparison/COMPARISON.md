# PrioritizedTPN 与主流时间 Petri 网/时间自动机模型对比评估

本文基于 `hw.json` 及其 4 个定向扰动用例（共 5 组同语义算例），在 **6 个对比工具**（`PrioritizedTPN`、`UPPAAL 5.0.0`、`Oris / Sirio 2.0.5`、`Romeo 3.10.13 CLI`、`PToPNer`、`Tina 4.0.0 Linux Docker`，已按约定排除 GUI-only 的 `CPN Tools`）上开展对比分析。本文重点对比**形式化模型本身的表达力、语义精确性与状态空间特性**，并在末尾简要对比工具与工程实现层面的差异。

---

## 一、核心语义澄清：究竟谁在“重置时钟（Reset）”，谁在“继续计时（Resume）”？

**并非所有对比工具都采用了 Reset 时钟。** 必须严格区分各工具底层数学模型的抢占时钟语义：

| 形式化模型类别 | 代表工具 | 变迁/任务被高优先级打断并恢复时的时钟行为 | 语义代价与根因 |
| :--- | :--- | :--- | :--- |
| **标准时间 Petri 网（Reset 模型）** | **Oris / Sirio 2.0.5**（抑制弧+优先级 TPN）、**Romeo CLI `.cts`**（`when` 守卫 TPN） | **重置时钟（Reset / Newly-Enabled）**：高优先级抑制或守卫失效时，当前变迁时钟被丢弃；恢复使能后从 `[eft, lft]` 重新计时 | 无法保留“抢占前已执行的进度”，在多阶段/多任务交错中会产生**响应时间高估漂移**乃至**伪饥饿**。（注：Romeo 仅 GUI `.xml` 的 Scheduling TPN 支持多面体秒表挂起，其 CLI `.cts` 文本模型采用普通守卫重置语义。） |
| **秒表时间自动机（SWTA）** | **UPPAAL 5.0.0** | **继续计时（Freeze & Resume）**：通过位置不变式中的时钟导数 `x' == 0/1` 显式冻结和恢复局部执行时钟 | 原生可达性虽保留秒表语义，但引擎使用 **DBM 区域过近似**（查询结果提示 `MAY be satisfied`），在复杂抢占链下会丢失部分对角线约束而引入理论保守度 |
| **秒表时间 Petri 网（SwTPN）** | **Tina 4.0.0**（`-W` / `-S`） | **继续计时（Freeze & Resume）**：秒表抑制弧 `!-1` 冻结时钟、`?-1` 重置时钟 | 精确多面体模式（`-W`）会**直接丢弃静态优先级约束**（`WARNING: priorities forgotten`）；保留优先级的 `-S` 模式则依赖 DBM 过近似且仍需手动抑制弧保持有界 |
| **单点确定优先级 PToPN** | **PToPNer** | **继续计时（Resume）**：`is_suspend = 1` 时记录累计进度 `H[t]`，被抢占后从剩余时间恢复 | **不支持连续执行区间 `[BCET, WCET]`**，所有变迁时间必须是单点确定整数，无法建模执行时间不确定性与最佳情况路径 |
| **优先级时间 Petri 网（PrioritizedTPN）** | **PrioritizedTPN（本项目）** | **精确继续计时（Stopwatch Freeze & Resume）** + **支持非抢占区间 `suspendable=no`** | 在网模型层面原生统一 **`[BCET, WCET]` 连续区间**、**静态/动态优先级抢占恢复**、**跨核脱核通信延迟**与**共享锁协议**；引擎层以 **DBM 状态类图 + 连续时间路径线性规划（Path-Timing LP）** 消除 DBM 秒表过近似，保证 `wcrt_exact = true` |

---

## 二、形式化模型层面的核心优劣对比表

| 模型维度 | **PrioritizedTPN（我们）** | **UPPAAL SWTA** | **Oris / Sirio TPN** | **Romeo CLI `.cts`** | **PToPNer PToPN** | **Tina SwTPN** |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **时间不确定性建模** | **连续区间 `[BCET, WCET]`（支持多段）** | 连续区间 | 连续区间 | 连续区间 | **单点整数确定时间**（无 BCRT/时间反常） | 连续区间 |
| **抢占时钟语义** | **原生冻结-恢复（Resume）+ 可选不可抢占** | 冻结-恢复（导数 `x'=0/1`） | **Reset（重算）** | `.cts` **Reset**（GUI `.xml` 支持多面体 Resume） | 冻结-恢复（单点 `is_suspend`） | 冻结-恢复（`!-1`） |
| **优先级与调度策略语义** | **原生 FP / EDF / FIFO / LLF（含异构核组合）** | 需手写全局状态函数与所有模板条件 | 仅静态整数优先级（`Priority`）+ 同优先级 FIFO | `.cts` 仅手工 `when` 条件 | 仅静态浮点优先级 `prior` | `-W` **丢弃优先级**；`-S` 支持静态偏序 `pr` |
| **跨核通信与同步语义** | **脱核通信变迁（`core=-1`）+ Fork/Join 自动建模** | 需手工建中间状态与 channel 同步 | 需手工拼装中间库所与延迟变迁 | 需手工编写缓冲状态与变迁 | 需手工拆分通信与抢占变迁 | 需手工拆分缓冲库所与延迟变迁 |
| **共享资源与互斥锁协议** | **原生支持 Spin / PIP / PCP / SRP 锁语义** | 需手工编写复杂阻塞与优先级继承逻辑 | 需手工构建资源库所与优先级提升网 | 无原生锁协议模型 | 仅基础互斥资源库所 `c1` | 仅基础信号量库所 |
| **精确性与状态抽象机制** | **DBM 状态类 + 连续路径 LP 精确认证（无秒表过近似误差）** | **DBM 秒表过近似**（`MAY be satisfied`） | DBM 状态类（无秒表，无法保留被抢占进度） | DBM 状态类（`.cts` 无秒表） | 离散单点时间推进表 | `-W` 多面体（丢优先级）；`-S` DBM 过近似 |
| **调度语义专用约简** | **影响锥投影、优先级投影、多核对称约简、年龄支配剪枝** | 仅通用局部对称性 | 无调度感知约简 | 无调度感知约简 | 无约简 | 仅通用 Petri 网等价约简 |

### 模型优劣深度分析

1. **为什么模型层需要同时具备“区间 + 抢占挂起恢复 + 优先级”？**
   - 去掉**区间 `[BCET, WCET]`**（如 `PToPNer`）：模型只剩下单条确定性执行轨迹的 WCET 校验，既无法给出任务的 `BCRT` 与抖动（Jitter），在多核/有依赖 DAG 上更无法捕捉著名的 **Timing Anomaly（上游提前完成反而拉长下游阻塞）**。
   - 去掉**抢占挂起恢复 Resume**（如 `Oris` 标准 TPN、`Romeo CLI`）：即使只是在依赖边 `A -> B` 上增加 `1 tick` 的通信缓冲延迟，低优先级任务也会因为利用通信空隙提前上核、随后被重置，导致**最坏响应时间虚假膨胀**甚至判定本可调度的系统出现**永久饥饿**。
   - 去掉或破坏**优先级约束**（如 `Tina -W`）：多面体虽然能精确计算秒表，却放弃了静态优先级 `pr`，使得同核多任务在优先级反转测试下出现非法交错路径。
2. **PrioritizedTPN 的模型折中（弱点与适用边界）**
   - **弱点/限制**：PrioritizedTPN 是面向**实时调度与任务依赖图（TDG）**的专用领域模型，适合并发任务、共享锁、周期/偶发释放与多核抢占分析，但不像 `UPPAAL`、`Tina`、`Romeo` 那样直接提供通用任意 C 风格数据结构、复杂状态变量循环或通用完整 TCTL 公式编辑器（本工具将调度关心的核心性质内置为可调度性、精确 BCRT/WCRT、截止期违约、全局与局部死锁检测）。
   - **优势所在**：正因为聚焦调度域，才能在模型层把 **FP / EDF / FIFO / LLF**、**PIP / PCP / SRP 锁协议** 与 **脱核通信边** 原生内建为语义一等公民，并用 **DBM 状态类 + 连续路径 LP（[path_witness_lp.h](file:///e:/local-repos/PrioritizedTPN/src/verify/path_witness_lp.h)）** 躲开多面体爆炸和纯 DBM 秒表过近似两端的陷阱。

---

## 三、5 组定向算例 × 6 工具实测结果与模型差异验证

以 [hw.json](file:///e:/local-repos/PrioritizedTPN/test/fixtures/motivating-examples/hw.json) 为基准（`A:[4,6] prio=97 period=20 -> B:[2,3] prio=98`，`F:[2,10] prio=96`，边延迟 `1`），构造 4 组定向修改用例（位于 [benchmarks/hw_comparison/cases/](file:///e:/local-repos/PrioritizedTPN/benchmarks/hw_comparison/cases)）：

1. **`hw_zero_comm`**：边延迟改为 `0`（无通信空隙，无抢占发生）。
2. **`hw`**（原算例）：边延迟 `1`（`F` 利用空隙运行 `1 tick` 后被 `B` 真抢占 1 次并恢复）。
3. **`hw_comm2`**：边延迟改为 `2`（最优情况下 `F=2` 可在 `B` 到达前趁通信空隙提前跑完，使 `BCRT(F)` 降至 `6`）。
4. **`hw_multi_preempt`**：将 `F` 改为 `[12, 14]`（跨过周期 `t=20`，累计遭受 `3` 次抢占：`B1`、`A2`、`B2`）。
5. **`hw_prio_swap`**：对调 `A(96)` 与 `F(97)` 优先级（`B(98) > F(97) > A(96)`，`F` 先执行并阻塞 `A`）。

### 实测对照表（Windows 5 工具 + Docker `ubuntu-test` Linux Tina 4.0.0）

| 用例 | 指标 / 关注点 | **PrioritizedTPN** | **UPPAAL 5.0.0** | **Oris / Sirio 2.0.5**（Reset） | **Romeo 3.10.13 CLI**（Reset） | **PToPNer**（单点 WCET） | **Tina 4.0.0**（Docker `-W` / `-S`） |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`hw_zero_comm`**<br>（零通信延迟，0 抢占） | 状态 / 迁移<br>`F` 响应时间<br>耗时 | **`7 / 7`**<br>**`[8, 19]`**<br>`36.29 ms` | `6 stored / 7 explored`<br>`[8, 19]` (`MAY`)<br>`59.66 ms` | `7 / 7`<br>`[8, 19]`（准确）<br>`144.82 ms` | `7 / 7`<br>`[8, 19]`（准确）<br>`41.41 ms` | `14 / 13` markings<br>单点 WCRT=`19`<br>`583.00 ms` | `-W`: `7 / 7`（丢 `pr`）<br>`-S`: `7 / 7`<br>`326.40 ms` |
| **`hw`**<br>（1 tick 延迟，1 次抢占） | 状态 / 迁移<br>`F` 响应时间<br>耗时 | **`9 / 9`**<br>**`[8, 19]`**<br>`37.00 ms` | `8 stored / 9 explored`<br>`[8, 19]` (`MAY`)<br>`65.83 ms` | `9 / 10`（多竞态边）<br>**误偏为 `[9, 20]`**<br>`148.07 ms` | `9 / 10`<br>**BCRT 误移至 `9`；`AF[0,20]` 假反例**<br>`31.53 ms` | `17 / 16` markings<br>单点 WCRT=`19`（捕捉 `B_preemptF`）<br>`580.80 ms` | `-W`: `9 / 9`（丢 `pr`）<br>`-S`: `9 / 9`<br>`311.69 ms` |
| **`hw_comm2`**<br>（2 tick 延迟，早完成分支） | 状态 / 迁移<br>`F` 响应时间<br>耗时 | **`10 / 11`**<br>**`[6, 19]`**<br>`34.19 ms` | `10~14 / 10~15`<br>`[6, 19]` (`MAY`)<br>`56.13 ms` | `10 / 12`<br>早分支 `[6,8]`；抢占支 **`[10,20]`+竞态**<br>`155.76 ms` | `10 / 12`<br>`EF[0,6]=true`；**`AF[0,21]=false`**<br>`30.96 ms` | `17 / 16` markings<br>WCRT=`19`；**漏测 `BCRT=6`**（`AF<=6` 为假）<br>`579.88 ms` | `-W`: `10 / 11`（丢 `pr`）<br>`-S`: `10 / 11`<br>`341.63 ms` |
| **`hw_multi_preempt`**<br>（`F=[12,14]`，跨周期 3 次抢占） | 状态 / 迁移<br>`F` 响应时间<br>耗时 | **`15 / 17`**<br>**`[18, 32]`**<br>`34.71 ms` | `12~20 / 13~24`<br>`[18, 32]` (`MAY`)<br>`64.47 ms` | `9 / 10`<br>仅 `[19,20]` 侥幸完成，**最坏永久饥饿 `∞`**<br>`162.60 ms` | `9 / 10`<br>`EF[0,18]=false`；**`AF[0,100]=false`（永久饥饿）**<br>`30.18 ms` | `26 / 25` markings<br>单点 WCRT=`32`（`<=31` 为假）<br>`567.13 ms` | `-W`: `9 / 9`（丢 `pr`）<br>`-S`: `9 / 9`<br>`316.72 ms` |
| **`hw_prio_swap`**<br>（`F(97) > A(96)`，优先级反转） | 状态 / 迁移<br>`A` / `F` 响应时间<br>耗时 | **`10 / 11`**<br>**`F:[2,10]`, `A:[4,16]`**<br>`33.80 ms` | `9~10 / 10`<br>`F:[2,10]`, `A:[4,16]` (`MAY`)<br>`55.17 ms` | `10 / 11`<br>`F:[2,10]`, `A:[6,16]` / 稳态 `[4,6]`<br>`155.19 ms` | `10 / 11`<br>`AF[0,10](F)=true`, `AF[0,16](A)=true`<br>`29.14 ms` | `20 / 19` markings<br>单点 WCRT: `A=16`, `F=10`<br>`582.91 ms` | `-W`: `9 / 11`（**丢 `pr` 导致 `A/F` 非法交错**）<br>`-S`: `5 / 5`<br>`333.96 ms` |

### 从 5 组实测直接看到的建模规律

1. **Reset 模型仅在“零抢占”或“非抢占优先级调度”下才准确**：在 `hw_zero_comm`（0 抢占）和 `hw_prio_swap`（`F` 先跑完、全程未被打断）下，Oris 和 Romeo CLI 给出了与 PrioritizedTPN 完全相同的响应时间；一旦进入发生真抢占的 `hw`、`hw_comm2`、`hw_multi_preempt`，两者均出现 `+1` 偏移直至**虚假饥饿（`AF[0,100]=false`）**。
2. **单点时间模型（PToPNer）必然遗漏区间最佳分支与抖动**：在 `hw_comm2` 中，`F` 的区间下界 `2` 让它能在 `2 tick` 通信空隙直接结束（`BCRT=6`），而单点 WCET=`10` 的 PToPNer 完全看不到这条路径（`AF<=6` 恒假），且状态数在仅 3 个任务、3 次抢占下已扩增至 `26` 态。
3. **Tina `-W` 与 `-S` 的内在割裂**：部署进 Docker `ubuntu-test` 的 Linux 版 Tina 4.0.0 修复了 Windows `-W` 访问冲突崩溃问题，能顺利运行 `libpolkal.so` 多面体求解；但实测直接印证了 `-W` 必然丢失 `pr` 静态优先级约束（`hw_prio_swap` 退化为 `9 / 11` 混合状态图），而 `-S` 为避免 `A_fire` 时钟过近似爆炸必须手工加抑制弧 `A_ready?-1` 保持有界。

---

## 四、工具与工程实现层面的简要对比

1. **高层任务图自动编译 vs 手工底层建网**：`PrioritizedTPN` 接收几十行结构化 TDG JSON 自动完成降维（通信变迁、可抢占标记、调度规则、锁协议），并配套 DOT/Mermaid/Metrics 导出；其余工具均需人工维护底层 Petri 网、自动机模板或 Java 建网代码（且 `PToPNer` 对输入格式存在 Windows CRLF 换行、`p/c` 开头库所名且长度 `<=4` 字符等硬限制）。
2. **指标一键完备性**：`PrioritizedTPN` 单次命令直接返回全任务精确 `BCRT` / `WCRT` / `jitter` / `worst_interference` / `max_preemptions` / 最坏见证路径，并内置 `ptpn allocate` 进行确定性核分配寻优；而 `UPPAAL` / `Romeo` / `PToPNer` 需逐任务编写查询或手工二分，`Tina` 需人工添加超时观测变迁，`Oris/Sirio` 需自行在 Java 代码中过滤迭代停止条件并解析 DBM 约束。
3. **跨平台与运行依赖**：`PrioritizedTPN`、现代 `UPPAAL` 与 `Romeo CLI` 为原生 C++ CLI（单次几十毫秒）；`Oris / Sirio 2.0.5` 强依赖 Java 24 运行时；`UPPAAL 5.0.0` 依赖在线租约 License；`Tina 4.0.0` Windows 版在多面体 `-W` 模式下崩溃，需通过 Linux 容器（见 [Dockerfile](file:///e:/local-repos/PrioritizedTPN/benchmarks/hw_comparison/tina/Dockerfile) 与 [setup_ubuntu_test.ps1](file:///e:/local-repos/PrioritizedTPN/benchmarks/hw_comparison/tina/setup_ubuntu_test.ps1)）统一承载批处理运行。
