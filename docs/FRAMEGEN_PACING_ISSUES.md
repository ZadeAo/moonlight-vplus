# 帧生成节奏问题记录与拟真检查清单

本文记录 Frayxel / 插帧节奏相关问题的根因、修复和每次拟真必须验证的项目。
修改节奏、槽位、延迟、相位、捕获链路后，先按第 4 节跑拟真，全部通过再打包给设备测速。

## 1. 已遇到的问题与根因

### 1.1 固定 3×（40fps→120Hz）节奏漂移与卡顿
- 现象：`pacing summary(surface)` 的 `postInt/contentInt avg` 长期大于 8.33ms，周期出现 16~100ms 长帧。
- 根因：
  - 固定 120fps 内容周期与输入 PTS 漂移，旧信用/相位逻辑周期性重复或漏帧；
  - 输入 PTS 存在 22/28ms 交替抖动时，固定倍率按原始间隔 1/3、2/3 均分，输出槽位出现同槽覆盖或跳槽。
- 修复：
  - 输出按 `presentationFps` 网格统一调度；
  - 真实帧吸附到最近网格刻度，插帧落在网格刻度上；
  - 固定倍率支持至少 3 个插帧槽位容量（`fxInterpCapacity`），抖动导致跨 4 格时补帧避免空槽。

### 1.2 三槽 + Pacing 延迟导致 AHB 复用阻塞（越改越卡）
- 现象：`AHB reuse wait tag=realOutput wait=20~40ms`，采集 worker `native` 耗时几乎全部是等待；上游频繁 `replaced` 丢帧。
- 根因：
  - `burstLead` / 固定延迟使用被丢帧污染过的 `fxSmoothedIntervalMs`（25ms 漂到 100ms），锚点把整条输出排到约 104ms 之后；
  - SurfaceFlinger 上屏前一直持有 AHB lease，而 `realOutput` 3 槽 × 25ms = 75ms 回收周期撑不住；
  - 采集线程在 `waitAhbReuse` 无限阻塞，输入节奏进一步恶化形成正反馈。
- 修复：
  - 输入间隔改用 16 样本去两端异常值的截尾均值，锚点只建一次；
  - 输出前瞻量、固定/动态延迟按 `interpOutput` / `realOutput` 池回收周期限幅；
  - `realOutput` 扩到 4 槽并与输入 job slot 解耦，按租约状态挑空闲槽；
  - 采集线程任何复用等待都必须有界，禁止无限阻塞。

### 1.3 延迟限幅日志刷屏 + 自动重锚每帧触发
- 现象：`pacing re-anchor` 每帧触发清空队列，`pacing delay capped` 每帧变化；调度相位每帧跳变。
- 根因：
  - 输入间隔用 9 点中位数，22/28 交替样本下奇数窗口中位数逐帧翻转；
  - 15% 间隔变化阈值过敏感，触发 `clearPresenterQueue`。
- 修复：
  - 截尾均值消除交替抖动翻转；
  - 删除自动重锚逻辑，只在输入配置/会话重建时重新锚定；
  - 限幅日志加变化阈值和限频。

### 1.4 1 帧输入抖动缓冲下重影（第一轮）
- 现象：0 帧缓冲流畅，1 帧缓冲出现重影。
- 根因：
  - 延迟增大后 `realOutput` 租约回收余量不足，2ms 有界等待超时直接丢输入帧；
  - Frayxel 用相隔 2 帧（50ms）的图像做光流，产生明显拖影。
- 修复：`realOutput` 4 槽 + 输入/输出槽解耦，消除丢输入帧。

### 1.5 1 帧输入抖动缓冲下轻微重影（第二轮）
- 现象：无丢帧、节奏 8.33ms 完美，但仍有轻微重影/拖影感。
- 根因：真实帧已吸附到输出网格，但插帧相位仍按原始抖动 PTS 比例计算，真实帧前后出现速度突变：
  - 例：28.3/21.7ms 交替输入时，显示时间轴运动步长变成 `8.3/8.3/11.6/5.0ms`，速度突变 2.3 倍。
- 修复：
  - 插帧相位按吸附后真实帧占用的网格刻度均匀分配（跨 3 格 = 1/3、2/3；跨 4 格 = 1/4、2/4、3/4）；
  - 插帧内容时间戳不再由 `phase × raw span` 反推，改为网格刻度 `interpContentNs` 贯穿同步/异步上屏链路。

### 1.6 1 帧缓冲下轻微重影的日志核对（第二阶段）
- 新日志（02:11 会话，buffer=1）：
  - 稳态 `contentInt avg=8.33ms / postInt avg=8.33ms` 基本无槽位异常，也无 AHB 租约等待/丢帧；
  - 启动预热/重同步帧（cadence break 抑制插帧的帧）会退回原始 PTS 内容时间戳，窗口内出现 `contentInt min=7.81 max=13.74ms` 的短时偏差；
  - 02:11:24 连续出现 4 次 `cadence break gap=73.9/83.4/95.2/98.4ms`，每次都会清队列 + 重置 Frayxel + 重锚。
- 结论：稳态排期已达标；剩余轻微重影更可能来自 Frayxel 光流本身在真实帧吸附后的插值质量，以及偶发 70~100ms 输入缺口触发的 cadence 重置（配合 1.7 采集突发丢帧修复一起验证）。
- 第二轮修复：
  - cadence break 不再清空输出网格状态（保留锚点/刻度），避免重锚造成相位跳变；
  - 被抑制插帧的帧（cadence 恢复/高输入旁路）仍推进网格并取吸附后的网格时间戳 `adaptivePlan.realContentNs`，只是不生成插帧；
  - 拟真：正常 25ms + 70ms 缺口（缺口帧被抑制）输出内容时间戳全部为 8.33ms 网格倍数，无非网格间隔。

### 1.7 0 帧延迟下周期性卡顿（约每数秒一次）
- 现象：0 帧延迟刻意无缓冲，稳定段 8.33ms，但每隔数秒出现一次 40~180ms 长帧，5 分钟日志出现 32 次 `Frayxel cadence break`。
- 根因：
  - 输入 PTS 间隔出现 60~135ms 缺口（约为正常 25ms 的 1.5~5 倍）；
  - 每次 `cadence break` 会清空 Presenter 队列、重置 Frayxel 历史、抑制一帧插帧并重锚，形成可见顿挫；
  - 疑似采集回调 `FramegenCapture.onImageAvailable` 使用 `acquireLatestImage()`，网络突发/调度延迟导致一次交付多帧时静默丢弃旧帧。
- 修复：
  - `FramegenCapture.onImageAvailable` 改用 `acquireNextImage()` 循环排空所有就绪帧，按顺序进入有界 FIFO 输入队列（`MAX_PENDING_FRAMES=4`，`MAX_IMAGES=4`），不再用 `acquireLatestImage()` 静默丢弃突发中间帧；
  - 队列满时丢弃最旧帧并打日志 `Framegen input queue full; dropped oldest ts=... totalDropped=...`，不再无声丢帧；
  - 拟真：三帧同时突发到达时 FIFO 保持原始顺序与 25ms PTS 间隔，不触发 cadence break。

### 1.9 采集 FIFO 修改后画面冻结
- 现象：进入串流后只显示前 4 帧左右，随后画面不再更新；10 秒后退出串流。
- 日志证据：
  - `acquireNextImage failed: maxImages (4) has already been acquired, call #close before acquiring more.` 反复出现；
  - `Framegen worker timing processed=1..4` 后再无新帧处理，`Frayxel async consumer exited jobs=3`。
- 根因：
  - `MAX_IMAGES` 与 `MAX_PENDING_FRAMES` 都设为 4；回调循环一次排空时最多会同时持有 pending 队列 4 帧 + worker 处理中 1 帧；
  - 达到 `MAX_IMAGES` 后继续 `acquireNextImage()` 抛异常并 break，触发该回调的那帧已就绪但未入队，后续不再有新的 image-available 回调，画面冻结。
- 修复：
  - 将 `MAX_IMAGES` 提升到 6，保持 `MAX_PENDING_FRAMES=4`，保证 `MAX_IMAGES > MAX_PENDING_FRAMES + 1`，循环内不会撞到 maxImages 上限；
  - 新增该约束说明，后续调整队列深度时必须同步检查。

### 1.8 NPU 超分已移除
- 已移除 UI 开关、配置项、`NpuAssets`、Native `NpuUpscaler` 接入、QNN 运行时库和 FSR4 资产/源码/着色器编译项。
- 原因：功能链路复杂、失败回退开销高，且与当前节奏/重影问题无关，先收敛到稳定的 GPU 上采样路径。

### 1.10 1 帧输入抖动缓冲严重鬼影（第三轮，根因：AHB 租约提前释放/复用撞上显示）
- 现象：固定 3×（40fps→120Hz）0 帧延迟流畅；1 帧输入抖动缓冲日志 `pacing summary` 8.33ms 完美、无丢帧/无等待超时，但画面严重鬼影。
- 0/1 帧拟真对比（`buildAdaptivePtsPlan` 与输出排期同一模型）：
  - **输入给 Frayxel 的数据完全相同**：同一批输入帧、同一 `realTick`/跨格数、同一 `phases`/`interpContentNs`、同一 `generations`/`outputMask`、同一 `validMask`（0/1/2 帧缓冲在 steady、28.3/21.7 交替、±3ms 随机、3 帧突发、95ms 缺口场景下 plan 完全一致）。
  - **唯一差异是输出目标整体后移**：1 帧缓冲 `pacingDelayNs` 生效约 23.7ms（修复后 25ms），映射到 120Hz vsync 后整体后移 3 个槽位，`desiredPresentTime` 与内容间隔仍严格 8.33ms，槽位无重复/无跳槽。
  - 但真实帧的“生产→上屏”提前量从 0 帧的 43~52ms 增加到 71~78ms（+约 25ms）；真实帧输出槽 `acquireFrayxelRealSlot(ctx, jobSlot)` 固定优先 `jobSlot`（0/1/2 循环），同一 realOutput AHB 每 **3 个输入帧≈75ms** 就被再次写入。
- 根因：
  - `onSurfaceTransactionCommit` 在 OnCommit 回调里提前释放 `PresentReadLease`；但 NDK 文档明确 OnCommit 只表示事务 apply、准备上屏，**不代表 buffer 已可复用**，buffer 要等 `OnComplete`（真正上屏后）才可重写。
  - 0 帧缓冲：上一真实帧 latch 后，下一次写同一 AHB 还有约 16~32ms 余量（>1 vsync），不会撞上显示读取。
  - 1 帧缓冲：延迟把真实帧上屏推到 latch≈arrival+73~78ms，而真实帧槽 3 输入（75ms）就复用，下一帧 GPU 写入只比上一帧 latch 晚 **5.6~7.9ms（<1 个 vsync=8.3ms）**，正好落在 OnCommit→OnComplete 窗口内；SurfaceFlinger/显示仍在读取该 AHB 时又被覆盖，表现为严重鬼影/撕裂。日志因为没有等待/超时且 lease 被提前删除而完全正常。
- 修复：
  - `onSurfaceTransactionCommit` 仅记录 commit 时间用于诊断，不再释放租约；`onSurfaceTransactionComplete` 中 `releasePresentFrame` 才释放租约与 AHB。
  - 真实帧输出槽改为 cursor 轮转分配（全部槽位均匀复用），realOutput 池 4→6 槽、1080p 及以下 interpOutput 池 8→12 槽，保证 OnComplete 释放前的在途帧有足够槽位。
  - 延迟上限 `maxSafeDelayNs` 的余量从 1 个输出周期增加到 2 个输出周期（覆盖上屏到 OnComplete 的回调尾延迟）。
  - `pacing summary(surface)` 新增 `releaseLag=%.2fms`（OnComplete 相对 desiredPresentNs 的最大延迟），用于设备核对池余量。
- 拟真（修复后，`verify_sim` 模型）：
  - 200 组 ±3ms 随机抖动：0/1 帧缓冲均 0 丢输入帧、0 跳过插帧、0 同槽；真实帧复用相对 OnComplete 释放的最小余量从修复前的 5.6ms 提升到 46.9ms（interp 53.1ms）；
  - 2 帧缓冲 delay 被限幅到 48.67ms，槽位无重复，最小余量 real 26ms / interp 36ms；
  - 1 帧缓冲 target 后移后内容间隔仍全部 8.33ms（交替抖动场景修复前偶发一次 16.66ms 跳槽也随之消失）。

### 1.11 1.10 修复后设备日志观察（09:05–09:06 会话）
- 版本：`moonlight-vplus-release-24f10f4c-20270101-085012.apk`（`interpCap=3 async=1 mult=3`，`interpOutput pool slots=12`）。
- 1 帧输入抖动缓冲（09:05:30–09:06:12）：
  - 稳定段 `pacing summary`: `postInt/contentInt avg=8.33ms min=8.06~8.17 max=8.54~8.69ms`，`late>1ms=0`，`releaseLag=0.00ms`（启动首窗口 1.38ms）。
  - `pacing delay` 实测 25.03~25.70ms（按稳定输入间隔 1 帧，未触发上限），`pts slot anchor delay≈25ms`。
  - 无 `all realOutput slots busy`、无 `interpOutput acquire timeout`、无 `AHB reuse wait`、无 `same-slot`（稳定段）。
  - 启动/切换分辨率（1080p→1080p/1088）阶段有一次 52ms worker native 停顿，FIFO 积压 3 帧后触发 `slot 0 busy dropped=4 frames` 和同槽丢弃，属停顿后的连锁反应，需继续观察是否在稳态复现。
- 2 帧输入抖动缓冲（09:06:12 切到 2 帧，session 重建）：
  - `input jitter buffer 1 -> 2 frames`，`pacing delay capped 66.67 -> 48.67ms (interpPool=12 realPool=6 baseLead=43.00ms)`，锚点 delay 48.67ms。
  - 首窗口（含 session 重建）`releaseLag=26.76ms`，之后稳定段 `releaseLag=0.00ms`。
  - 该会话稳定段多次出现 `postInt max=16.5~74.9ms`、`contentInt max=16.67~108.33ms` 的偶发长间隔，需结合是否网络/采集突发或 2 帧缓冲换池压力继续核对。
- 用户体感结论：1 帧输入抖动缓冲鬼影已解决；**2 帧缓冲仍偶尔出现鬼影**（待后续排查：2 帧延迟 48.67ms 时真实帧租约持有时间进一步拉长、释放回调 `releaseLag` 峰值 26.76ms 与偶发长间隔可能让 AHB 复用余量再次收紧）。

### 1.12 渲染右侧黑边（SurfaceControl 显示几何用了流分辨率而非视图尺寸）
- 现象：16:9 流在折叠屏展开态（StreamView 实际 bounds `0,370-2184,1598`，即 2184x1228）上，除正常的上下黑边外，右侧还有一条宽约 264px 的黑边。
- 根因：
  - `enqueueAhbToPresenterLocked` 把 `displayWidth/displayHeight` 直接设为 AHB 源尺寸 1920x1080，并传给 `ASurfaceTransaction_setGeometry(dst={0,0,displayW,displayH})`；
  - 文档规定 `destination` 是父窗口坐标空间，即 SurfaceView 的视图像素尺寸 2184x1228，而不是视频缓冲尺寸；
  - 于是子 SurfaceControl 只绘制在父视图左上 1920x1080 区域，右侧 264px（以及底部 148px 并入下黑边）露出背景黑色。
  - 窗口/屏幕尺寸等于流分辨率（如 1920x1080 屏幕）时看不出，屏幕宽于流宽时才会暴露。
- 修复：
  - `FramegenInterceptor.configureOutputSurface(surface, viewWidth, viewHeight)` 从 `Game.surfaceChanged` 传入 active `StreamView` 的实际像素尺寸，经 JNI 传给 `setOutputWindow`；
  - 同一 Surface 重新 layout/旋转/折叠时也更新视图尺寸并重置窗口配置缓存；
  - 异步呈现的 `displayWidth/displayHeight` 改为视图尺寸（0 时回退源尺寸），完整填充 SurfaceView；上下黑边仍由 StreamView 的 16:9 布局自然产生。

## 2. 约束与不变量

- 输出槽位映射必须严格单调：同一 vsync 槽位只保留最新帧；连续输出内容周期应等于 `1e9 / presentationFps`。
- 节奏延迟（固定/动态）和锚点前瞻必须小于 AHB 池回收周期；任何等待都必须有界。
- 锚点在前瞻超过预算或输入间隔估计修正时必须可自愈，禁止把 100ms 级错误 lead 永久固化。
- 真实帧与插帧的内容时间戳、Frayxel 插值相位必须来自同一时间轴，禁止一个用网格一个用原始 PTS。
- 0 帧缓冲的目标是“最低延迟 + 重同步”，但不能因采集侧静默丢突发帧而放大卡顿。
- AHB 租约只能在 `ASurfaceTransaction` 的 OnComplete（buffer 真正释放）之后释放；禁止在 OnCommit 提前释放后让生产者重写。
- 0/1/2 帧输入抖动缓冲只允许平移输出 `desiredPresentTime`，不得改变输入给 Frayxel 的帧序列/相位/内容时间戳。
- 池容量必须覆盖“present lead + OnComplete 回调延迟”：1080p 及以下 interp 12 槽、real 6 槽；`maxSafeDelayNs` 余量扣 2 个输出周期。
- 抓帧/消费耗时：1080p 30~60fps 输入、3~4× 插帧时每 job 应稳定低于输入周期 25ms。

## 3. 设备日志必看指标

- `stage3.3c: pacing summary(surface)`：`postInt/contentInt avg` 应≈8.33ms；`max` 不应反复出现 40ms+；`releaseLag` 应在 1 个 vsync 左右，不能持续大于 2 个输出周期。
- `AHB reuse wait` / `still leased` / `all realOutput slots busy` / `interpOutput acquire timeout`：应极少或为 0。
- `interpOutput AHB pool slots=12`、`realOutput` 6 槽生效（异步启动无降级日志）。
- `same-slot queue/surface drop`：应极少；频繁说明槽位映射或锚点有跳变。
- `pacing re-anchor` / `pacing delay capped`：不应隔帧刷屏。
- `Frayxel cadence break`：次数应与真实源端断流对应，不应每数秒一次。
- `Frayxel async consumer job`：`fence/retire/interp/real` 总耗时不能逼近输入周期。
- `Frayxel stream ready`：确认 `mult`、`interpCap`、`async=1` 符合预期，且无 NPU 相关启动。

## 4. 每次拟真必过清单

每次修改节奏 / 槽位 / 延迟 / 相位 / 捕获相关代码后，先跑拟真（至少覆盖下列场景）：

1. **稳定 40fps × 3（120Hz 面板 8.330ms）**
   - 输出槽位：1800 张输出中应为 1799 次单步递增，允许 ≤1 次因周期漂移的跳槽；
   - 0 次同槽覆盖、0 次丢帧、0 次 AHB 等待。
2. **交替抖动 28.3/21.7ms（平均 25ms）**
   - 截尾均值估计稳定在 25ms（不得在 22/28 之间翻转）；
   - 锚点只建立一次；
   - 运动时间步长最大/最小比应尽量接近 1（目标 ≤1.35；修复前 2.31 不合格）。
3. **随机 ±3ms PTS 抖动 200 组**
   - 输出槽位无持续跳槽/同槽；
   - 运动步长平均偏差 `|ratio-1|` 应 ≤0.10（修复前 0.153）。
4. **1 帧 / 2 帧输入抖动缓冲**
   - 输入给 Frayxel 的 plan（帧序列、phases、interpContentNs、generations）与 0 帧逐帧一致；
   - 延迟生效但不得超过池安全上限（修复后 1080p cap≈48.67ms，1 帧=25ms）；
   - 不得出现 `realOutput` 租约超时、丢输入帧或 `interpOutput` 跳过；
   - 复用余量（下一次写入相对上一帧 OnComplete 释放）应 >1 个输入周期，至少 >2 个 vsync；
   - 缓冲 0/1/2 的输出内容时间轴一致，仅整体平移。
5. **突发到达（25ms 均匀 PTS，一次到达 3 帧）**
   - 所有帧必须按原顺序保留（有界 FIFO），溢出必须记录 `Framegen input queue full` 日志和 PTS；
   - 不得触发 cadence break 清空 + 重锚。
6. **慢帧 / 重同步**
   - 单个 60~100ms 缺口不得导致持续重锚或队列雪崩；
   - 恢复后 `postInt/contentInt` 回到 8.33ms。
7. **编译与打包**
   - `:framegen:assembleRelease` 无错误；
   - 确认 APK 不含 QNN/FSR4 NPU 资产与库；
   - 确认日志中 `Frayxel stream ready` 无 NPU/GPU fused 异常。

## 5. 拟真脚本建议模板

在临时目录运行 Python 时间轴模型（不提交生成物），至少输出：
- 槽位差分直方图（步数 0/1/2/3/4 的计数）；
- 输入间隔估计时间序列（最小/最大/中位）；
- 输出运动时间步长 ratio（最大、最小、最大/最小比、平均 |ratio-1|）；
- 延迟池占用峰值与等待次数。
只有以上指标全部满足第 4 节阈值，才进入设备测速。
