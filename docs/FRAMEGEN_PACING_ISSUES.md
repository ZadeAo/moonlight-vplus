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

### 1.13 输出 AHB 池改为按需动态扩容（内置最大值）
- 目标：降低开启帧生成时的固定内存占用，同时保留高延迟/突发场景的安全余量。
- 策略：
  - bootstrap 只预分配基础池：`interpOutput` 4 槽、`realOutput` 4 槽（async 必需的基础/额外各槽），不再一开始占满最大槽位。
  - 内置最大值（硬上限）：`kMaxInterpOutputBuffers=12`、`kRealOutputSlots=6`；但按输出分辨率限制有效上限：
    - ≤1080p：interp 最大 12 槽、real 最大 6 槽；
    - >1080p：interp/real 最大都 4 槽（延迟上限自动归零，避免 4K 池膨胀）；
    - `realUpscaleEnabled` 路径保持 bootstrap 静态分配（6 槽），避免输出缩放路径动态扩容未验证。
  - 两条扩容触发：
    1. **节奏延迟需求**：输入间隔估计稳定（`pacingIntervalNs>0`）后，当配置的固定/动态延迟需要更多槽位才能不被 `maxSafeDelayNs` 限幅时，按公式计算目标槽数向上扩容（真实帧额外 +1 槽吸收突发）。插帧池由 dispatch 写入 `requestedInterpSlots`，消费线程在下一个 job 前扩容；真实帧池在 dispatch 线程直接扩容。
    2. **实际性能压力**：`acquireInterpOutputBuffer` 找不到空闲槽时先尝试扩容一槽再看是否还需要等待/超时；`acquireFrayxelRealSlot` 全部被租约占满时也先尝试扩容一槽，再走 2ms 有界等待/丢帧降级。
  - 扩容按 AHB + VkImage/import 一次性追加，日志 `interpOutput AHB pool grown -> x/y slots`、`Frayxel realOutput pool grown -> x/y slots`；`Frayxel stream ready` 新增 `interpPool=初始/上限 realPool=初始/上限`。
  - descriptor 池在 async 模式下始终分配 9 个 set（3 input + 6 real），动态新增真实帧槽仅更新对应 set 的 binding1，不重建管线。
- 预期节省（1080p）：
  - 0 帧缓冲：初始/稳态仅按压力使用 4~8 interp + 4 real，较固定 12/6 省约 30~47 MiB；
  - 1 帧缓冲：按需扩到 10 interp + 5 real，较固定 12/6 省约 16~24 MiB；
  - 2 帧缓冲：按需扩到上限 12/6，与之前一致；
  - >1080p：real 固定上限 4，较之前 6 槽在 1440p/4K 省约 28~63 MiB。

### 1.14 动态池 1 帧缓冲 `realOutput` 目标偏小导致偶发卡顿
- 现象：动态池版本选 1 帧输入抖动缓冲后偶尔卡顿。
- 日志核对：
  - 1 帧缓冲启动时 `interpPool` 扩到 11/12、`realPool` 只扩到 5/6；
  - 稳态段 `contentInt max=16.67ms` 偶发（输入到达 35~50ms 抖动导致网格跨度 5 格，而单帧最多 3 插帧，少一个 8.33ms 槽位；该现象静态池版本也存在，属输入抖动本身）；
  - 11:56:02–06 输入出现 90~113ms 到达间隔（网络抖动），连续触发 cadence break；期间 `realOutput` 5 槽被突发租约占满，dispatch 进入等待/扩容并连锁出现 `Frayxel async: slot N busy; dropped=4~8 frames`，直到 `realOutput pool grown -> 6/6` 后才恢复。
- 根因：按平均延迟估算的 `realEst+1` 只给了 5 槽，未覆盖 OnComplete 释放延迟尖峰（历史实测 releaseLag 可达 20~27ms）与 3 帧突发叠加；静态池 6 槽原本可以扛住这类突发。
- 修复：动态池计算真实帧目标时改为 `realEst + 2` 槽（内置上限仍为 6，高分辨率仍 4），1 帧缓冲启动即扩到 6/6，不再在抖动突发中等待或中途扩容。
- 说明：输入本身 90~113ms 到达中断超过 1 帧缓冲（25ms）吸收能力，cadence break 属预期重同步；动态池要保证的是不再因池不足产生额外 job slot 连锁丢帧。

### 1.15 1 帧偶发卡顿：解码到达时刻直接进入插帧内容时间轴（含 Balanced 串流帧间隔对比）
- 现象：动态池修复后 1 帧输入抖动缓冲仍偶发卡顿；`fg_dyn2.log` 稳态无池超时/busy 丢帧，但仍频繁出现：
  - `Frayxel cadence break suppress interp gap=66~120ms`（每 2~10 秒一次）；
  - `pacing summary contentInt max=16.67ms` 在多数 1 秒窗口出现一次（avg 8.40~8.54ms），对应该窗口少一个 8.33ms 槽位。
- 根因：
  - MIN_LATENCY 下 `deliverDecodedFrame` 用 `codec.releaseOutputBuffer(bufferIndex, System.nanoTime())`，插帧采集到的 `Image.timestamp` 是**解码到达/释放时刻**，不是视频内容 PTS；网络/解码回调抖动直接进入插帧时间轴。
  - 固定 3× 网格（120Hz 刻度，单帧最多 `fxInterpCapacity=3` 个插帧）只能填满跨度 ≤4 格的输入间隔；到达间隔 >37.5ms 会吸附到 5 格，超出单帧插帧能力 → 少一个槽位（16.67ms 空洞）；>60ms 触发 cadence break 清队列 + 重置 Frayxel。
  - 动态 AHB 池已不再参与该问题（稳态 real 6/6、interp ~10/12，无 timeout/drop）。
- 串流帧间隔「强制最低延迟 vs 平衡」拟真对比（40fps×3，1800 帧/场景，模型复刻 `buildAdaptivePtsPlan`/`assignOutputPtsSlotDue`/`HostCadenceClock`/Balanced 队列 limit=2 + Choreographer vsync 释放）：
  - Balanced（Choreographer 每 vsync 最多释放 1 帧，队列 2，满时丢最旧）：不消除网络/到达断档的 cadence break（与 MIN_LATENCY 次数相同），额外增加约 8~10ms 延迟，并在 90~120ms 突发时因队列满丢 28~43 个输入帧；对 16.7/33.3ms 主机节奏做 vsync 量化反而把空洞从 0 放大到 106 次（±4ms 抖动场景 142→171）。
  - 结论：Balanced 不是正确方向，保持开启插帧时强制最低延迟。
  - host PTS 映射（`needsHostPtsMapping` 在插帧采集激活时为 true，MIN_LATENCY 释放时间戳改用 `HostCadenceClock.presentTimeNs(hostPtsUs, 1e9/refreshRate)`，alpha-beta/PI、cushion 3×MAD+1ms）：90ms/120ms 网络断档场景 cadence break 14→0 / 11→0；最大卡顿从 116.67/150ms 降到 58.33/83.33ms；+14ms 到达尖峰造成的空洞 43→0；混合场景空洞 142→10；代价是断档后内容时间轴落后于到达时间，突发帧通过同槽合并快进追平，平均延迟 +2~6ms（cushion 3/1 相比原到达时间戳）。
- 修复：
  - `MediaCodecDecoderRenderer` 新增 `framegenCaptureOutputActive`（解码器输出 Surface 真正切到插帧 ImageReader 时置 true，重新配置/回退直出时置 false）；
  - `needsHostPtsMapping` 增加 `framegenCaptureOutputActive` 条件，使插帧采集期间解码输入侧记录 host PTS（RTP 时间戳映射）；
  - `deliverDecodedFrame` 的 MIN_LATENCY 分支在 `framegenCaptureOutputActive && senderPtsUs >= 0` 时使用 `hostCadenceClock.presentTimeNs(...)` 作为 Image timestamp，否则保持 `System.nanoTime()`；切换采集 Surface 时重置 `hostCadenceClock`，首帧/每 600 帧打印 `Framegen host PTS timestamp mapped` 用于真机核对。
  - 仅改插帧采集激活后的解码输出时间戳语义；非插帧路径（SurfaceView 直出）仍用 `System.nanoTime()`，不影响普通串流。
- 拟真后设备验收指标：`Framegen host PTS timestamp mapped` 出现且 lead 在数 ms 量级；稳态 `pacing summary contentInt max` 不应每秒出现 16.67ms；`Frayxel cadence break` 仅在真实源端缺帧时出现。

### 1.16 host PTS 映射下的迟到重排（平移输出时间轴）
- 1.15 真机验证（12:53 会话，1 帧缓冲、固定 3×）：
  - host PTS 映射生效：`Framegen host PTS timestamp mapped n=1 ... lead=4ms`、`n=600 ... lead=10ms`；
  - cadence break 从旧 5 次/23s 降到 1 次/22s，`contentInt max=16.67ms` 窗口 13/28→3/22；
  - 但 `contentInt max >= 40ms` 窗口从 5/28 升到 14/22（41.7/50/58.3/66.7/75/83.3/108.3ms），content 均值 8.55→9.05ms：**变差**。
- 根因：host PTS 映射后的内容时间不含网络到达延迟。某帧晚到超过排期余量（正常排期目标提前量约 50~70ms，取决于插帧/真实帧内容时间位置）时，同一帧的 2 个插帧 + 真实帧（或突发多帧）在 `assignOutputPtsSlotDue` 里被逐个钳到同一个 `now+lead` vsync；入队同槽覆盖丢旧帧，多个输出塌成 1 个 → 画面一次跳过 40~100ms。稳态同槽丢弃计数 <120 时日志不打印，所以没有 `same-slot` 日志。
- 修复（`assignOutputPtsSlotDue`）：
  - 触发条件：排期目标 `targetNs` 已落到最小呈现边界 `minBoundaryNs = nowNs + leadNs - postOffsetNs` 之后（即映射时间落后到达时间超过当前排期预算）。
  - 动作：不再独立钳制，而是把 `g_outputPtsBaseOffsetNs` 按 vsync 整数倍整体平移，使当前输出落到 `ceil_vsync(minBoundaryNs)`；若与 `g_outputPtsLastBoundaryNs` 冲突则顺延到 `lastBoundary + vsyncPeriod`（保留上一帧内容，不覆盖）。平移后同一帧的插帧/真实帧及后续帧保持原有 8.33ms 相对间距。
  - 日志：`stage3.3d: late timeline shift +Xms lag=Yms lastBoundary=Z`（前 8 次及每 60 次打印一次）。
  - 平移量按 vsync 取整且持续作用于后续排期，等价于把这次迟到后的输出时间轴整体后移；延迟只在超过当前余量时增加，重复相同大小的网络断档不会无限累加（只有更大的断档会继续抬高时间轴）；阶段重置/重锚（配置切换、cadence 重建等）会归零。
- 拟真（2400 帧/场景，模型复刻 `assignOutputPtsSlotDue` 与 `HostCadenceClock`，1 帧缓冲）：
  - 40~90ms 随机断档：内容间隔 max 33.3ms/同槽丢 41 → 平移后内容间隔 8.33ms、同槽丢 0（仅启动 22），post 最大间隔仍是一次真实断档（25~50ms 视起点），平均延迟 +20~25ms；
  - 65ms 周期断档：内容空洞 19→0，总平移 16.7ms；
  - 90ms 周期断档：内容空洞 15→0，总平移 50ms，最大内容间隔 58.3→8.3ms；
  - 120ms 周期断档：内容空洞 11→0，总平移 75ms，最大内容间隔 83.3→8.3ms；
  - 旧到达时间戳方案同场景内容空洞 14~28 次、最大 100~150ms，作为对照。
- 真机验收指标：稳态 `pacing summary(surface)` 的 `contentInt max` 应基本维持 8.33ms，不再出现 41.7~108.3ms 倍数跳变；`late timeline shift` 次数与真实网络断档对应；`same-slot queue/surface drop` 稳态应极少。

### 1.17 0 帧延迟在迟到重排后连续卡顿（HostCadenceClock 映射慢漂移）
- 现象：1 帧输入抖动缓冲流畅，切到 **0 帧**后很卡。
- 真机日志（13:24 会话，1 帧缓冲版本 APK，固定 3×）：
  - 0 帧会话（13:24:07–28，`pacing delay=0.00ms`）在 13:24:12.395–14.623 连续出现 8 次 `late timeline shift +8.33ms lag=3.75~10.02ms`，累计平移 66.7ms；
  - 对应窗口 `postInt max=16.6~16.7ms`（每次平移拍一次双倍间隔），之后才恢复 8.33ms；
  - 1 帧会话（13:24:49–25:26，`delay≈24.7ms`）0 次 late shift，`contentInt/postInt max` 基本 8.33ms；之后 1 帧用户确认流畅。
- 根因：
  - `HostCadenceClock` 的 PI 滤波（Kp=1/64、Ki=1/2048）在启动阶段解码/采集积压、迟到后会把 `estimatedOffsetNs/skewNs` 抬高；恢复后 `mapped - arrival` 出现约 +90ms 的瞬态并缓慢回漂（日志锚点 `pts-arrival`：10.638s +92ms → 10.933s +95ms → 14s 后逐渐回落）；
  - `pts slot anchor` 在瞬态期间建立，`g_outputPtsBaseOffsetNs = boundary - pts` 把 +90ms 映射提前量固化进锚点；之后映射时间相对到达时间缓慢回漂几十 ms，固定排期目标逐渐落到 `now+lead` 之后；
  - 0 帧缓冲 `delay=0` 的排期余量只有 ~12~17ms（最早插帧输出比真实帧再早 2~3 个 vsync），映射每回漂 8~10ms 就触发一次 ±vsync 迟到平移，连续 8 次；1 帧缓冲 delay≈25ms 余量更大，且反复 cadence break 重锚后锚点建立在映射稳定阶段，所以未触发。
- 修复：
  - 新增 `FramegenPtsClock`（`HostCadenceClock.kt`）：插帧采集专用 host PTS → 本地单调时间映射，用最近 96 帧 `min(now - hostPts)` 作为传播偏移基准，加 2ms cushion；启动积压/网络迟到只会让当前帧映射略落后到达时间（由迟到重排按需处理），不再产生 PI 积分项的几十 ms 慢漂移；host PTS 回退或间隔 >2s 时清空窗口重锚；
  - `MediaCodecDecoderRenderer` 插帧路径改用 `framegenPtsClock.mappedTimeNs(hostPtsUs, nowNs)`，并在解码配置、采集 Surface 切换时重置；
  - 保留 1.16 的迟到重排机制。
- 全模式拟真矩阵（2400 帧/场景；`old_pi` vs `min`，含固定倍率×3、自适应帧率、固定延迟 0/1/2、动态延迟 30s/p95/100ms；动态延迟模型使用到达 late 样本分位并受 AHB 池安全延迟上限约束）：
  - `steady+jit3`：两套映射所有模式均 0 空洞、0 平移、0 同槽，latAvg 44.1/69.1/94.1ms（d0/d1/d2），动态 44~52ms；
  - `startup_backlog90`：`old_pi` 在 d0/d1/d2 下各触发 1~2 次平移（总 25~75ms），自适应模式多 1 次 resync；`min` 映射同样只按真实 90ms 迟到触发 1~3 次平移，且不产生后续慢漂移；
  - `stalls_40_90ms`（周期 50~95ms 网络断档）：`min` 固定×3 d0/d1/d2 内容空洞全部为 0（`maxC=8.3ms`），同槽丢帧 22（启动）→稳态 0，平移 2~3 次（总 33~83ms，只对应超出排期余量的真实断档）；d2 最大 post 间隔 25ms、平移 1 次；自适应模式 resync 次数与 `old_pi` 一致（d0/d1 15 次、d2 8 次），无额外退化。
  - 结论：1.16 的迟到重排 + `FramegenPtsClock` 最小偏移映射在所有倍率/延迟模式下均不再出现“连续小步平移卡顿”。

### 1.18 自适应模式 resync 改为映射内容间隔/输出积压触发
- 问题：1.17 拟真中 `stalls_40_90ms` 下自适应模式 d0/d1 有 15 次 resync、d2 有 8 次，并产生 15 个内容空洞（最大 66.7ms），固定倍率模式却是 0 空洞。
- 根因：自适应路径的 `adaptiveResync` 仍按**到达间隔** `arrivalGapNs` 触发（`excessGapNs > pacingDelayNs + max(2*targetPeriodNs, ema*3/4)`）；网络 50~95ms 到达断档超出预算就 `clearPresenterQueue("adaptive-resync")` + 重置网格重锚 + 400ms 冷却，丢掉了已排期输出并造成内容跳变。host PTS 映射后内容时间仍平滑，这些断档本应由迟到时间轴平移吸收。
- 修复（`dispatchFrayxelLocked` 自适应重同步段）：
  - 间隔触发改用**映射内容时间间隔** `contentGapNs = effectiveTimestampNs - prevTimestampNs`，EMA `adaptiveContentGapEmaNs` 也改为统计内容间隔；
  - 触发条件：`contentGap - ema > pacingDelayNs + max(2*targetPeriodNs, ema*3/4)`（reason=`content-gap`）、`contentGap > max(250ms, ema*4)`（reason=`hard-content-gap`）、或输出积压超预算（reason=`output-backlog`）；
  - 输出积压新增 PTS 槽位统计 `outputPtsBacklogExcessNs(now, pacingDelay + burstLead)`：用 `g_outputPtsLastBoundaryNs` 扣除迟到平移累计量 `g_outputPtsLateShiftNs`，避免主动平移被误判为积压；
  - 到达迟到不再触发 resync，继续由 `assignOutputPtsSlotDue` 的迟到时间轴平移处理。
- 全模式拟真矩阵（2400 帧/场景，新映射）：
  - `stalls_40_90ms`：自适应 × d0/d1/d2/动态全部 resync 0、内容空洞 0（与固定倍率完全一致）；固定/自适应均仅在真实超出排期余量的断档触发 2~3 次迟到平移；
  - `steady+jit3`、`startup_backlog90`：自适应各延迟模式与固定倍率一致，0 内容空洞、0 resync；
  - `host_content_gaps`（主机真实丢帧造成 50/75ms 内容间隔）：自适应仍会按内容预算触发 resync（d0 16 次、d1/d2 5 次），固定倍率按内容间隔触发 5 次 cadence break，说明内容时间轴真实断裂时重同步仍生效。

### 1.19 0/1 帧迟到平移超过 AHB 池安全预算导致严重鬼影
- 现象：安装 `141716`（FramegenPtsClock + 自适应 resync 改动）后 0 帧和 1 帧出现严重鬼影。
- 日志（14:26/14:27 会话，固定 3×）：
  - 0 帧：`late timeline shift +66.63ms lag=63.82ms`，随后 interp 池按需扩到 10/12、real 扩到 6/6；pacing summary 仍 8.33ms 完美；
  - 1 帧：`late timeline shift +49.97ms lag=45.51ms`，interp 池 11/12、real 6/6；
  - 两场会话都只发生了一次大迟到平移，之后稳态内容/上屏间隔严格 8.33ms，但画面鬼影严重。
- 根因：
  - 迟到平移和节奏延迟一样会增加输出领先量；此前 `maxSafeDelayNs` 只对 `pacingDelayNs` 限幅，没有限制 `g_outputPtsLateShiftNs`；
  - 1.16 平移后总有效延迟 `delay + shift`：0 帧 66.6ms、1 帧 75ms，超过当时 interp 池上限 12 槽对应的安全预算（`12*8.33 - baseInterpLead(34.66) - leadMargin(16.67) ≈ 48.67ms`）；
  - 池安全余量被击穿后，OnComplete（latch 时）释放的 AHB 槽位会在显示扫描完成前被下一个输出复用，产生持续重影/拖影；日志里 pacing 间隔和 releaseLag 仍然完美，难以从间隔指标看出。
  - 另：1 帧用 old 1305/132050 版本流畅是因为当时 HostCadenceClock 映射方差更大，没有触发迟到平移；141716 换成 FramegenPtsClock 后映射更稳定但 lead 更贴近到达，网络 45~63ms 抖动直接触发大平移暴露该问题。
- 修复：
  - `kMaxInterpOutputBuffers` 12→16（1080p 及以下上限 16；>1080p 仍 4 槽；仅按需增长，稳态 0/1 帧池占用不变）；
  - dispatch 每帧按**池上限**计算安全延迟预算（1080p：interp `16*8.33-34.66-16.67≈82ms`，real `6*25-43-16.67≈90ms` → 总有效延迟预算约 82ms），发布 `g_outputPoolBaseInterpLeadNs` / `g_outputPoolOutPeriodNs` / `g_outputMaxExtraDelayNs`；
  - 输出池按 `effectiveDelay = pacingDelayNs + g_outputPtsLateShiftNs` 预申请扩容（0 帧迟到平移后也会预扩 interp/real 池），并把 `pacingDelayNs` 与迟到平移总量一起限制在预算内；
  - `assignOutputPtsSlotDue` 的迟到平移只允许使用剩余预算（按 vsync 对齐取整）：`appliedShift = min(rawShift, floor((maxExtra - delay - lateShift)/vsync)*vsync)`，平移前立即把 interp 池扩到覆盖新总延迟所需槽数；预算不足时记录 `late timeline shift capped` 并走最小呈现边界兜底，不再突破池安全预算。
- 拟真矩阵（恢复覆盖固定倍率/自适应 × 固定延迟0/1/2/动态，2400帧/场景）：
  - 单次大迟到事件（对应真机 45~66ms 平移）：全部落在 82ms 预算内，可完整平移，0 内容空洞、0 稳态同槽、最大有效延迟≤82ms；
  - 连续多次断档（累计平移耗尽 82ms 预算后）：后续断档会触发 capped 兜底，出现少量 16.7ms 内容空洞（固定×3 d0/d1/d2 各 4 窗，最大 16.7ms），不再超出池预算，避免鬼影；
  - 稳态/启动积压/主机真实丢帧场景与 1.18 一致，自适应 resync 行为不变。
- AHB 鬼影拟真（`fg_sim_ghost` 模型，新增到每次拟真清单）：
  - 模型：按 Framegen 输出顺序模拟消费线程写入时间（job 处理 5ms）、`desiredPresent` latch 上屏、显示扫描窗口 `[latch, latch+vsync]`；`OnComplete` 在 latch 释放 lease；池按 cursor 轮转取空闲槽，取不到且未达上限时扩容，达到上限时等待最早释放槽；**若新输出写入槽时上一帧仍处于扫描窗口内则记 ghost 事件**；旧配置=cap12/平移无池预算/池不按 lateShift 预扩容，新配置=cap16/平移≤82ms/按 delay+lateShift 预扩容。
  - 结果（2400 帧/场景，覆盖固定倍率×3 与自适应 × 固定延迟 0/1/2/动态）：
    | 场景 | 模式 | 旧 ghost 事件 | 新 ghost 事件 | 新 interp/real 最大池 |
    |---|---|---|---|---|
    | steady+jit3 | 全部 8 种 | 0 | 0 | 4~12 / 4~6 |
    | startup_backlog90 | d0/dyn（固定+自适应） | 118 | **0** | 15~16 / 6 |
    | startup_backlog90 | d1/d2 | 0 | 0 | 16 / 6 |
    | stalls_40_90ms | d0（固定/自适应） | 298 | **0** | 16 / 6 |
    | stalls_40_90ms | d1（固定/自适应） | 238 | **0** | 16 / 6 |
    | stalls_40_90ms | d2 | 0 | 0 | 15 / 6 |
    | stalls_40_90ms | 动态延迟 | 294 | **0** | 16 / 6 |
  - 与真机现象一致：旧配置 0/1 帧在迟到平移场景有大量扫描期复用（鬼影），2 帧因 delay 48.67ms 预扩容到 12 槽而无鬼影；新配置在所有模式/场景均为 0 ghost 事件，最大池只在大迟到/动态延迟时按需扩到 15~16，稳态仍 4~12。

### 1.20 突发 1~7s 网络卡顿（非节奏回归）与 capped 平移表现
- 真机（144736，1 帧缓冲，固定 3×）14:51:20~38 突发非常卡；前 19s 稳态 `pacing summary` 全部 `postInt/contentInt avg=8.33 max=8.33ms late=0`，确认鬼影修复正常。
- 卡顿期间日志证据：
  - `moonlight-common-c`: 控制包 RTT 从正常升至 `net latency: 1117ms` → `1916ms` → `5128ms`，packet loss `0.013412%` → `0.071259%`；`moonlight-jni: Too much pending audio data: 40~55ms`；
  - 帧映射时间落后 worker 到达 1.05s→3.30s（anchor `arrival - pts = 3306ms`）；固定路径 cadence break gap 1053ms、7127ms；
  - Framegen 侧 `late timeline shift capped 1049.61->49.98ms lag=1049.39ms maxExtra=82.00ms`，拒绝把 1s 迟到全部加到输出延迟（否则必然突破 AHB 安全预算产生鬼影）；随后画面短暂冻结/同槽丢旧帧，是 1s/7s 内没有新帧到达导致（0/1 帧缓冲仅 0/25ms 延迟，无法覆盖秒级网络断档）；
  - 同窗口系统日志：SurfaceFlinger 在 20.959 执行了截屏 layer capture，ActivityManager 在 25s 左右集中启动 `com.tencent.mm`/`Aweme` 等进程与广播，thermal index ~61；可能是手机后台活动/网络拥塞叠加 EasyTier 隧道抖动。
- 结论与处理：
  - 不是迟到平移/池修复回归；capped 行为符合 1.19 安全预算；
  - 2 帧/动态延迟只能吸收几十 ms，秒级网络 RTT 突增只能由网络侧（EasyTier/WiFi/后台下载）解决；
  - 后续遇到“突然非常卡”先查 `moonlight-common-c net latency`、audio pending、anchor `arrival - pts` 与 cadence break gap，区分网络断档与帧生成节奏问题。

### 1.21 链路诊断指标：ENet ACK 处理/调度、worker 队列、GPU wait 与 RTT 同时间线
- 背景：1.20 中 RTT 从十几 ms 突然升至 1~5s，但 ENet 的 `roundTripTime` 是 `serviceTime - receivedSentTime`（见 `enet_protocol_handle_acknowledge`）：客户端控制线程被抢占/等锁、ACK 处理变慢，同样会抬高 ENet RTT。所以“RTT 高”不能直接等同于“外部网络慢”，需要把客户端各环节耗时放到同一秒级日志行里对比。
- 新增诊断（每秒随现有性能统计一起输出一行 `FramegenLinkDiag`，logcat 时间戳即统一时间线）：
  - `rtt` / `var`：沿用 `LiGetEstimatedRttInfo`（`peer->roundTripTime/Variance`，ms）；
  - `enetAckProcMax/Last`：控制线程在锁内进入 `serviceEnetHost` 处理收包/ACK 的耗时窗口峰值/最近值（ms）；`sendControlPacket` 路径的 `enet_host_service` 也计入；
  - `enetSchedMax/Last`：`enet_socket_wait` 返回 socket 可读后，到控制线程真正加锁进入 `serviceEnetHost` 的调度/锁等待耗时窗口峰值/最近值（ms）；
  - `workerQMax/avg(n)`：`FramegenCapture.drainFramesOnWorker` 从回调入队（`enqueueNs`）到 worker 开始处理的队列延迟窗口峰值/均值/样本数（ms）；
  - `gpuFenceMax/Last`：native consumer job 从 `jobStart` 到 `vkWaitForFences` 返回（fence 完成）的等待耗时峰值/最近值（ms）；
  - `upscaleMax/Last`：`upscaleImageFromLocked` 及 real upscale 路径的 GPU 等待耗时峰值/最近值（ms）。
  - 采样实现：`ControlStream.c`（`LiGetEnetDiagInfo`、`MoonBridge.getEnetDiagStats`，窗口峰值读取后清零）、`framegen_pipeline.cpp`（`takeLinkDiagSnapshot`）、`FramegenInterceptor.getLinkDiagSnapshot()`（窗口读取后清零），由 `MediaCodecDecoderRenderer.logFramegenLinkDiagnostics()` 合并打印。
- 日志行格式示例：
  `FramegenLinkDiag fg=1 enetConnected=1 rtt=12ms(var=3ms) enetAckProcMax=1.240ms(last=0.280ms) enetSchedMax=0.900ms(last=0.050ms) workerQMax=3.100001ms(avg=0.420ms,n=120) gpuFenceMax=9ms(last=5ms) upscaleMax=4ms(last=3ms)`
- 判读方法（看卡顿秒附近的同时间线行）：
  - `rtt` 高但 `enetAckProc/Sched`、`workerQ`、`gpuFence/upscale` 都低 → 客户端处理不慢，更可能是外部网络/EasyTier/对端或丢包重传（结合 `net latency`、packet loss、audio pending）；
  - `enetSchedMax` 高（几十~几百 ms）→ 控制线程被 CPU 调度抢占或长时间等 `enetMutex`（后台进程/截屏/热控/其它持锁发送路径）；
  - `enetAckProcMax` 高 → 本次 `enet_host_service` 内处理慢（大量收包/解密/回调或锁内被阻塞）；
  - `workerQMax` 高 → 帧回调已到（说明网络/解码已完成）但 framegen worker 来不及消费（CPU 忙或前序 job 超时）；
  - `gpuFenceMax` / `upscaleMax` 高 → GPU 提交/上采样等待慢（GPU 繁忙、驱动排队或 fence 迟到），属于插帧/渲染链路而非网络；
  - 与 `pacing summary`、`late timeline shift`、`cadence break` 同一时间窗口交叉核对，确认卡顿帧落在哪一段。

### 1.22 1s 断流后瞬间收到大量帧：追赶模式不插帧、快速追平后恢复
- 场景（拟真已加入 `fg_sim_matrix.py` 的 `silence_1s_burst` 与独立脚本 `fg_sim_catchup.py`）：40fps 内容，每个断流窗口 1s 内本应到达的约 40 帧全部攒到窗口结束瞬间一起放出，之后恢复正常到达；覆盖固定倍率/自适应 × 固定延迟 0/1/2 × 动态延迟。
- 期望行为：大量帧堆积时说明内容时间已落后实时，不应再对这些过期帧生成插帧（浪费 GPU 且延迟越拖越大）；应只渲染真实帧、按最早可呈现 vsync 直接上屏（同槽保留最新帧，快速跳过过期积压），等映射内容时间追平到达时间、恢复正常延迟后才恢复插帧。
- 实现（`framegen_pipeline.cpp`）：
  - 在 `dispatchFrayxelLocked` 中用 `catchupLagNs = arrivalNowNs - effectiveTimestampNs`（映射内容时间落后到达时间量）判定；进入阈值 `max(120ms, 3 × inputInterval)`，退出阈值 `max(12ms, min(25ms, inputInterval/2))`；状态保存在 `ContextResources::inputCatchupActive/inputCatchupFrames`，`g_statsMode = kModeCatchup(4)`；打日志 `Frayxel catchup enter/exit lag=..ms frames=..`。
  - 追赶期间强制 `suppressInterp = true`（generations=0，不生成插帧）、跳过自适应 resync、禁止重建输出 PTS 锚点；`assignOutputPtsSlotDue(..., catchupImmediate=true)` 忽略节奏延迟与迟到平移，直接把真实帧排到最近可呈现 vsync，且不改写 `baseOffset/lateShift`，避免把一次性追赶固化成长久延迟；异步 job 通过 `catchupBypass` 字段把该模式传给消费线程排期。
  - 退出追赶后沿用断流前的 `baseOffset` 与节奏延迟，内容时间已追平，目标槽位自然回到正常基线延迟并恢复插帧。
- 拟真结果（`fg_sim_catchup.py`，`mapper=min`，5 次 1s 断流，worker 真实帧 3ms/插帧帧 9ms 串行执行）：
  - 关闭追赶：每次断流后恢复约 508ms；迟到平移会把 baseOffset 永久抬高（延迟从 ~44ms 漂到 ~103ms），且追赶期间仍对积压帧生成插帧（被同槽大量丢弃，sameSlot 587 次）。
  - 开启追赶：每次断流后追赶 45 帧、最长 135ms，期间 `interpInCatch=0`；源到显示延迟恢复约 142ms 内回到基线+15ms，插帧在 158~208ms 恢复；稳态恢复后插帧/真实帧输出比仍为 80/40（约 2:1），baseOffset 不被固化（d0/d1/d2 基线分别保持 ~43/68/93ms）；全模式（固定/自适应 × d0/d1/d2/动态）一致，全矩阵 `silence_1s_burst` 的 `cInterp=0`、`shifts=0`。
  - 真机 Android 采集侧 `FramegenCapture` 的 `MAX_PENDING_FRAMES=4` 会在突发时丢弃更旧的积压帧，实际只保留部分尾部帧，追平只会更快；若尾部帧造成 >60ms 映射内容缺口，仍由既有 cadence break/自适应 hard-content-gap 路径兜底。

### 1.23 再次出现鬼影/拖影（153448 日志）：cadence 重建锚点写入瞬态迟到 + 丢帧未回滚网格
- 真机日志（153448，固定 3× 延迟 0，mode=1 async=1）：
  - 两次会话启动/突发时都因采集队列丢帧/worker 停顿出现多次 `Frayxel cadence break ... gap=100~527ms`，每次 cadence break 调 `clearPresenterQueue("cadence")` 推进 `g_presentPhaseGeneration`，导致下一帧重新 `pts slot anchor`；
  - 首次会话锚点：`offset=57.29ms`（lag=11.4ms）→ 31.195s 在 gap=95.87ms 后重锚 `offset=82.45ms`（该帧 arrival-pts=34.2ms）。第二会话：`58.00ms` → `91.63ms`（lag=48.6ms）→ `66.59ms` → `64.20ms`，短时间多次重锚/跳变。
  - 锚点把瞬态 `arrivalNow-effectiveTimestampNs` 直接写进 `baseOffset`，整段会话显示前瞻从 ~50ms 被永久抬到 ~80~90ms；interp 池按压力从 4 一路扩到 12/16、real 池扩到 6；40fps 下 real 槽位需同时容纳 ~4 个显示租约 + 异步在途 job，首次会话 16:30:40~42s 连续 `AHB reuse wait timeout tag=realOutput` / `all realOutput slots busy; dropped=1..8`（日志只打印前 8 次，后续节流），pacing `contentInt max` 升到 25~41ms，持续约 7s；
  - 丢帧路径在 `dispatchFrayxelAsyncLocked` 返回 false 前已由 `shouldBypassFramegenLocked`/`buildAdaptivePtsPlan` 改写 `g_adaptive.lastTimestampNs` 与网格 tick：下一帧按 25ms 间隔计算相位（1/3、2/3），但 Frayxel 实际上一帧是 50ms 前的 A，插值运动位置相对输出内容时间偏差 16.7ms/8.3ms，形成拖影；`Frayxel async dispatch dropped` 之后也没有回滚。
- 修复（`framegen_pipeline.cpp`）：
  - **cadence break 不再重建 PTS 锚点**：`assignOutputPtsSlotDue`/`anchorOutputPtsClock` 去掉对 `g_presentPhaseGeneration` 的清锚逻辑；锚点只在 `resetOutputPhaseClock()`/`invalidateOutputPtsAnchor()`（会话/配置/分辨率/帧率变更）显式清除；cadence break 清队列保留原内容时间轴锚点，避免输出时间轴跳变与重锚。
  - **锚点只吸收正常小滞后**：`anchorOutputPtsClock` 传入的 arrival 使用 `effectiveTimestampNs + clamp(arrivalNow-effectiveTimestampNs, 0, min(12ms, inputInterval/2))`，超出部分交给迟到平移/追赶模式；日志中的 34~49ms 瞬态迟到不会再固化进 `baseOffset`（steady 显示前瞻保持 ~53ms，而非 ~75~90ms），real 槽位需求回到 ~3 租约 + 在途 job，不再持续 all busy。
  - **异步丢帧回滚网格**：`dispatchFrayxelAsyncLocked` 失败（slot busy / realOutput 全忙等）时恢复 `adaptivePtsLastNs/AnchorNs/LastTick/TargetFps`、`fxOutputCredit` 与 `g_adaptive.lastTimestampNs`（回到上一帧），并打印 `Frayxel async dispatch dropped; rolled back grid/lastTs (rollbacks=..)`，保证 Frayxel 实际输入对与相位/内容时间戳一致。
- 拟真验证：
  - `fg_sim_anchor.py`：旧锚点 lag=34.2/48.6ms 时 steady lead≈75/90ms，新钳制后 ≈53ms；丢帧未回滚相位误差 16.7/8.3ms，回滚后 0ms。
  - `fg_sim_ghost.py`（含 1s 断流突发场景）全部模式新增 ghost=0；`fg_sim_catchup.py` 追赶结果无回归；`fg_sim_matrix.py` 全场景无回归。

### 1.24 弱网全面拟真与其他鬼影隐患（OnComplete 早于扫描窗口结束、前瞻预算未计锚点）
- 复盘 1.23 为何之前没发现：
  - 旧鬼影模型假定 `baseOffset` 接近固定 `baseInterpLead≈43ms`，lateShift 上限按 82ms 计算，总前瞻约 125ms 仍低于 interp 16 槽的 133ms；但 cadence break 重锚会把瞬态 `arrival-pts`（16~49ms）写进 `baseOffset`，且 1.23 之前锚点允许吸收 12ms，真实总前瞻可达 125~145ms，超过池容量与 real 槽位在途余量；
  - 旧模型把异步丢帧当作普通节流，没有模拟丢帧后网格/PTS 状态已推进导致 Frayxel 相位错位。
- 新增/加固的两个根因级修复（[framegen_pipeline.cpp](file:///d:/work/framegen/moonlight-vplus/framegen/src/main/cpp/framegen_pipeline.cpp)）：
  1. **AHB 租约延迟到扫描窗口结束后释放**：`ASurfaceTransaction_setOnComplete` 在 buffer 被 SF 接管/latch 前后就可能回调（日志 `releaseLag=0`），早于显示扫描 `[latch, latch+vsync]` 结束；旧逻辑在 OnComplete 立即 `releasePresentLease`，当池被占满时下一次 acquire 会复用刚 latch 的槽位，写入落在扫描窗口内即鬼影。新增延迟释放线程：所有已提交 SurfaceControl 事务（含 `dropPendingSurfaceSlot` 替换掉的旧事务）在回调后再保留一个 vsync 才真正 `releasePresentFrame`，从机制上保证复用一定发生在扫描结束之后。
  2. **前瞻预算纳入锚点实际偏移**：`maxSafeDelayNs = min(legacyHeadroom, maxContentLead - anchorOffset)`，其中 `maxContentLead = min((interpCap-1)×outPeriod, (realCap-2)×inputInterval)`（1080p 40fps 约 100ms）；把 `baseOffset-lateShift` 作为锚点偏移扣除，确保 `锚点偏移 + 节奏延迟 + 迟到平移 ≤ 池安全内容前瞻`，同时给在途 job 与延迟释放租约预留 2 个实帧槽位。
- 弱网拟真（`fg_sim_matrix.py` / `fg_sim_ghost.py` 新增 `weak_jitter15/30`（±15/30ms 抖动）、`weak_stall60/100/150`（定期 60/100/150ms 断档）、`weak_loss5`（5% 随机丢帧）、`weak_burst4`（每 1s 攒 4 帧突发）、`weak_mixed`（±20ms 抖动 + 4% 丢帧 + 120ms 断档），覆盖固定/自适应 × d0/d1/d2/动态延迟）：
  - 新配置（16/6 池 + 动态内容前瞻预算 + 延迟租约释放）所有弱网场景 `newGhost=0`、`newDrop=0`；interp 池峰值 ≤14/16，real 池按需长到 6/6，未出现 `localized all realOutput busy`；
  - 对比旧配置（12 槽 + 固定 82ms 预算 + OnComplete 即释放）在弱网下 d0 出现大量扫描期复用：`weak_jitter15` 767 次、`weak_jitter30` 649 次、`weak_stall100/150` 689 次、`weak_loss5` 615 次、`weak_burst4` 478 次、`weak_mixed` 173~221 次；d1/d2 因 delay 提高了槽位轮转余量在模型里为 0，但 d0 证明风险真实存在；
  - 弱网非鬼影观察：`weak_loss5/weak_mixed` 下固定倍率 cadence break 各 3~5 次；自适应模式对单帧丢失较敏感（content-gap 预算 18.75ms，单帧丢失 50ms gap 会触发 resync，30s 约 44~53 次，队列清理可能带来额外顿挫），后续若要优化可单独讨论放宽自适应单帧丢帧阈值，本次不改动既有 resync 语义。

### 1.25 自适应模式对丢帧敏感的原因与优化
- 原因：
  - 旧 `gapBudgetNs = pacingDelayNs + max(2*targetPeriod, ema*3/4)` 把节奏延迟误加进内容间隔预算：40fps→120Hz、固定延迟 0 时预算只有 `max(16.7ms, 18.75ms)=18.75ms`，丢 1 帧的 contentGap=50ms、excess=25ms 就触发 `content-gap` resync（清队列、drop 当前帧、重置网格/相位），5% 丢帧 30s 可触发 ~44~53 次；而固定倍率 cadence break 阈值是 60ms，单帧丢失 50ms 不会触发，所以自适应显得格外敏感；
  - d1/d2 因为 pacingDelay 25/50ms 被加进预算，反而碰巧能容忍单帧丢失（所以旧日志里 d1 只对连续丢 2 帧 resync、d2 几乎不 resync），进一步说明预算项本身不合理；
  - 旧的 EMA 更新 `ema=0.8*ema+0.2*gap` 会把单次丢帧的 2× gap 也按正常节奏吸收，偶发丢帧会拉大 ema，干扰后续阈值判断。
- 优化（`framegen_pipeline.cpp`）：
  - `gapBudgetNs = max(2*targetPeriod, ema*2.5)`，不再加 pacingDelay：40fps 下 62.5ms，可吸收单帧丢失（50ms±时间戳抖动）并交给统一网格的插帧填充；连续丢 2 帧（75ms）或 ≥250ms 硬断档才 resync，避免跨 75ms 以上大间隔插帧产生拖影；
  - EMA 改为鲁棒更新：`gap/ema` 在 [0.67,1.5] 内按 0.2 跟踪正常节奏/fps 缓慢变化，偏离该范围的丢帧离群 gap 仅按 0.05 慢速吸收；resync 帧也继续更新 EMA，避免源 fps 真变化时反复 resync。
- 拟真结果（`fg_sim_matrix.py` 弱网场景）：
  - `weak_loss5`（5% 丢帧）：自适应 d0 resync 53→**0**、clears 47→0、big_c（≥35ms 内容空洞）51→0、maxC 75→25ms；d1 5→0；动态延迟 5→0；d2 0→0；
  - `weak_mixed`（±20ms 抖动+4% 丢帧+120ms 断档）：自适应 d0 resync 44→**0**、clears 36→0、big_c 42→0、maxC 75→25ms；
  - `host_content_gaps`（源内容 50/75ms 缺帧）：自适应 resync 16→5（只保留双帧 75ms 缺口的 resync），d0/d1/d2/动态均保持稳定；
  - 全量 `fg_sim_ghost.py` 96 行（含全部弱网场景）`newGhost=0`、`newDrop=0` 无回归。

### 1.26 120fps 源流 + 自适应 120fps 鬼影（源帧率切换后锚点前瞻过大、高输入旁路未触发）
- 真机日志（173506，adaptive=PTS 120，async=1）：
  - 会话开始先以 40fps 输入运行（worker `observedFps=40`），17:41:33 后宿主切到 120fps（`observedFps=120.7`）；早期 40fps 阶段创建 PTS 锚点时 `burstLead=46.00ms`、`offset=64.75ms`（输入间隔估计 33.3ms），并累计 `late timeline shift totalShift=50.03ms`；
  - 源切到 120fps 后锚点仍保留 ~65ms 内容前瞻，而 realOutput 6 槽 × 8.33ms 只有 50ms 轮转周期 → 16 次 `all realOutput slots busy`、12 次 `AHB reuse wait timeout`、累计 dropped 600~960；同步 `Frayxel async dispatch dropped; rolled back` 触发后下一帧内容 gap 变成 16.7~25ms，网格又为缺口生成 1~2 个插帧（采样到 `mult=2/3`），造成 120fps 源流不该出现的插帧拖影；
  - 同时出现 45 次 `adaptive resync`（40 次 output-backlog，backlog 22~35ms > 16.7ms 预算）、2 次 presenter queue clear，正是因为旧锚点偏移 65ms 远大于 120fps 下 `burstLeadForBudget≈2ms`，`outputPtsBacklogExcessNs` 被恒定高估；
  - 高输入旁路始终 `high=0`：`shouldBypassFramegenLocked` 原先优先用 `timestampFps`（由 `lastTimestampNs` 差值计算），而异步丢帧回滚把 `lastTimestampNs` 恢复到上一帧，下一帧 timestampFps 只有 60fps，把 `inputFpsEma` 拖在 83~87 无法达到 `0.96×120=115.2`，形成“丢帧→EMA 低→不旁路→继续丢帧”的死循环；且 target>=100 且 tuning highBypass=0 时还会强制禁用旁路。
- 修复（`framegen_pipeline.cpp`）：
  1. `sampleFps` 优先采用采集侧按内容时间戳统计的 `observedInputFps`（不受异步丢帧回滚影响），EMA 上升沿用 0.25 加快跟踪；target>=100 始终启用 0.96/0.82 严格阈值高输入旁路，不再被 tuning 开关强制关闭。120fps→120fps 输入会在约 6 帧内进入 bypass，主路径只输出真实帧（`mult=1/mask=0`），不触发网格/插帧/resync。
  2. 高输入旁路与追赶模式共用 `immediateBypass` 排期：跳过 PTS 锚点/节奏延迟/迟到平移，真实帧直接排到最近可呈现 vsync（同槽保留最新），避免旧 65ms 锚点把 120fps 真实帧挤爆 realOutput 池；`assignOutputPtsSlotDue(catchupImmediate=true)` 也用于高输入旁路。（注：1.28 起仅追赶模式保留立即旁路，高输入旁路改为仍走 PTS 网格/锚点/节奏延迟平滑真实帧。）
  3. 1.24/1.25 的锚点钳制、丢帧回滚、延迟租约释放与自适应预算优化继续保留，低帧率源仍按网格插帧。
- 预期真机验证：120fps 源 + 自适应120 下日志应出现 `adaptive enter high-input bypass target=120 inputEma≈120`，随后不再出现 `adaptive resync`、`all realOutput slots busy`、`mult>1`；源切回 40fps 后 EMA 降到 98.4 以下经 3 帧退出旁路，恢复 3× 网格插帧。

### 1.27 源帧率变化时的锚点前瞻自适应（120→80 补帧能力与基偏移钳制）
- `120fps 源中途掉到 80fps` 时能否补回 120fps：
  - 高输入旁路有滞回（enter 0.96 / exit 0.82，低帧连续 3 帧），源从 120 掉到 80 后 EMA/滞回约 0.1~0.2s 才退出旁路；退出后统一 PTS 网格按 target 120Hz 继续排布：80fps 输入间隔 12.5ms 对应 1.5 个 8.33ms 网格，`buildAdaptivePtsPlan` 会在跨 2 格的真实帧间隙生成 1 个插帧、跨 1 格帧不生成，平均正好 1.5 输出/输入 = 120Hz 输出，Frayxel 相位按网格比例对齐。
  - 若 80fps 持续但低于滞回退出延迟（短暂 dip），旁路不会退出，期间只呈现真实帧（约 80fps）；持续 80fps 才会恢复插帧补到 120。
- 配套修复：源帧率切换后旧锚点（例如 40fps 阶段建立的 `baseOffset≈65ms`，或含迟到平移累计）可能超过当前输入帧率下池可承受的内容前瞻（120fps 下 real 6 槽只有 50ms 周期）。新增 `capOutputPtsBaseOffsetNs()` 每帧按 `maxContentLead - pacingDelay` 钳制锚点总偏移并同步收缩 `lateShift` 记账；real 内容前瞻上限改为 `realCycle - 2×inputInterval - outPeriod`（40fps≈91.7ms、80fps≈41.7ms、120fps≈25ms），`g_outputPtsLastBoundaryNs` 单调约束保证降基偏移时不会给 SF 发时间倒退的槽位，只会在旧槽位保留最新帧并快速过渡到新前瞻。

### 1.28 高输入旁路真实帧接入 PTS 网格平滑 + 删除旧“弱网补帧”选项
- 问题：串流 120fps + 自适应目标 120fps 时 `shouldBypassFramegenLocked` 进入高输入旁路（`suppressInterp=true`，本身不生成插帧是正确的），但 1.26 把高输入旁路与追赶模式一起设为 `immediateBypass`：跳过 PTS 锚点/节奏延迟/迟到平移，按到达时刻 `now + lead` 直接排最近 vsync。网络到达抖动直接进入上屏时刻，±3ms 抖动即出现大量 16.7ms 间隔与同槽覆盖（实测拟真稳态 253 次、±8ms 抖动 550 次、±15ms 抖动 594 次）。
- 修复（`framegen_pipeline.cpp`）：
  - 仅断流追赶（`catchupBypass`）保留立即上屏；高输入旁路只抑制插帧生成，真实帧仍使用 `buildAdaptivePtsPlan` 的 `realContentNs` 网格时间戳 + `anchorOutputPtsClock` 锚点 + 固定/动态节奏延迟 + `assignOutputPtsSlotDue` 迟到时间轴平移。`preferPtsSlots` 在自适应 PTS 模式下恒为真（即使呈现真实优先且当前帧被抑制）。
  - 高输入旁路退出后沿用同一条内容时间轴与锚点；跨源帧率切换的前瞻仍由 1.27 的 `maxContentLead` 与 `capOutputPtsBaseOffsetNs` 钳制，避免 6 个 real 槽被占满。
- 拟真（`fg_sim_highin.py`，120Hz 输入/目标 120，固定 d0/d1/d2/动态 × 立即旁路 vs 网格平滑，含 AHB 延迟租约鬼影模型）：
  - 稳态 ±3ms：旧同槽覆盖 258 次、occupancy 0.89、maxGap 16.7ms → 新同槽 0、occupancy 1.00、全程 8.33ms；平均延迟约 +8ms（锚点对齐 vsync 的固有显示前瞻）。
  - ±8ms：旧 occupancy 0.77 / 550 次 16.7ms 间隔 → 新 occupancy 1.00 / 0 次 gap>12ms；
  - ±15ms：旧 maxGap 25ms / 594 次 gap>12ms → 新 maxGap 16.7ms / 314 次；30/60ms 断档 maxGap 41.7/75ms → 33.3/66.7ms，p99 均为 8.3ms；
  - 40→120fps 切换：旧切换后 occupancy 0.89、198 次 16.7ms 间隔 → 新 occupancy 1.00、0 次；所有场景 `ghost=0`、`drop=0`、real 池峰值 ≤6；既有 `fg_sim_matrix.py` / `fg_sim_ghost.py` / `fg_sim_catchup.py` / `fg_sim_anchor.py` 全矩阵无回归（AHB 鬼影 96 行全部 newGhost=0/newDrop=0）。
- 同步删除 `checkbox_framegen_adaptive_enabled`（“弱网补帧”）选项、`FramegenAdaptiveController` 及其在 `Game.kt`/`FramegenRuntimePlanner.kt`/`StreamSettings.kt`/资源中的引用；该开关是旧的粗粒度整机性能模式切换，会覆盖自适应目标帧率的输出帧率/presentMode/内部分辨率，与新自适应 PTS 功能重叠且冲突。现在只有“插帧增强 + 帧生成模式（固定倍率/自适应目标帧率）”两条明确路径。
- 真机验收：120fps 源 + 自适应 120 时日志应出现 `pts slot anchor`（即使处于 `high-input bypass`），`adaptive resync` 0、`same-slot` 极少、`pacing summary(surface)` 稳态 `postInt/contentInt` 约 8.33ms、无 `all realOutput slots busy`/鬼影。

### 1.29 高输入旁路在自适应 PTS 模式下按缺口帧补插帧
- 真机 1.28 验证（19:50:14~19:51:03 稳定 120fps 会话）：
  - `pts slot anchor` 已能在 high-input bypass 期间建立（`offset=22.26ms burstLead=2.00ms`），98 次 `adaptive target` 采样全部 `bypass=1 high=1`，稳态无 `adaptive resync`/`late timeline shift`/`all realOutput slots busy`，`same-slot surface drop` 仅 1 条；
  - 但 48 个 1 秒 pacing 窗口里 20 个出现 1 次 `contentInt max=16.67ms`，其余 22 个稳定 8.33ms；`worker observedFps` 最低 118、`inputEma` 最低 118.2，输入队列丢帧=0、dispatch 丢帧无增长，判断为源端/网络偶发缺 1 帧；old 高输入旁路强制 `suppressInterp` 导致这些缺口直接呈现为 16.67ms 间隔。
- 修复（`framegen_pipeline.cpp`）：
  - 新增 `highInputAdaptivePlan = adaptivePtsCapable && g_adaptive.highInputBypass && slowCooldownFrames == 0`：自适应 PTS 模式下高输入旁路只改变 `robust/旁路状态` 与日志，不再无条件 `suppressInterp`。`buildAdaptivePtsPlan` 在正常 120fps 输入时 `interpCount=0`（仍只出真实帧），源端缺 1~2 帧导致网格跨 2/3 格时 `interpCount=1/2` 并按统一网格相位生成补帧；若缺口更大（`interpCount>2`）则跳过本帧补帧（只输出真实帧，避免 3~5 帧拖影/GPU 尖峰）；固定倍率高输入旁路和 `slowCooldown` 仍保持真实帧旁路。
  - 高输入旁路期间整段跳过自适应 resync 判定（120fps 下锚点偏移是正常显示前瞻，按 2ms burstLead 计算会被误判为 output-backlog；content-gap 在 GPU 卡顿时会反复清队列重锚），保持与 1.28 相同的稳定排期；仅做 ≤2 帧的小缺口补帧，大断档由 `buildAdaptivePtsPlan` 250ms 重置 / catchup 兜底。
  - 新增限频日志 `high-input gap fill interp=..` 与 `high-input gap fill skipped interp=.. (large gap)`；异步消费线程的 tag 修正为 `bypass && enqueuedInterp==0` 才标记 `real-bypass`，补帧帧记为 `real-pair`。
- 拟真（`fg_sim_highin.py`，新增 `src_gap_slow`：每 240 帧源端缺 1 帧，覆盖固定 d0/d1/d2/动态 × immed/smooth/gapfill，全场景 `ghost=0 drop=0`）：
  - `src_gap_slow`：smooth 的 >12ms 内容间隔 10 次 → gapfill 1 次（max 16.7ms→1 次，p99 8.3ms），occupancy 1.00；
  - `loss5`（5% 丢帧）：smooth >12ms 110 次 / big 6 次 → gapfill 11 次 / big 2 次，occupancy 0.95→0.99；
  - 稳态/jitter8/jitter15/stall30/stall60/burst4/40→120 切换与 1.28 结果一致；既有 `fg_sim_matrix.py`/`fg_sim_ghost.py`/`fg_sim_catchup.py`/`fg_sim_anchor.py` 全量回归通过（newGhost=0/newDrop=0）。
- 真机验收补充：120fps 源出现源缺帧时日志应出现 `high-input gap fill interp=1/2`，大断档出现 `high-input gap fill skipped interp=3..5 (large gap)`，`pacing summary(surface)` 的 `contentInt max` 应尽量保持 8.33ms；稳态仍保持 `mult=1/mask=0` 不插帧。

### 1.30 音视频共用动态抖动延迟算法（独立参数 + 额外延迟）与音频抗抖模式
- 需求：音频在原有低延迟直通模式之外新增“动态延迟”抗抖模式避免弱网破音；音视频动态延迟共用同一套算法实现，但窗口/分位/最大延迟/额外延迟/最小延迟参数各自独立配置；额外延迟默认 5ms、范围 0~1000ms；最小延迟保底音频默认 40ms、视频默认 0ms，范围 0~1000ms，公式为 `max(minDelay, 抖动分位 + extraDelay)`。
- 共享算法（`app/src/main/jni/moonlight-core/dynamic_jitter_delay.hpp`，header-only，视频 `framegen_pipeline.cpp` 与音频 JNI `dynamic_jitter_delay_jni.cpp` 编译同一份实现）：
  - 输入到达间隔 `gap∈(1ms,500ms)` 才采样；`late=max(0, gap - max(4ms, 期望间隔))`；样本保留最近 `windowSeconds` 秒（0~300，0 表示关闭抖动统计）；
  - 最多每 50ms 重算一次，按 `percentile`（0~100，默认 95）取晚到抖动分位值，并按 `maxDelayMs`（0~1000，默认 100）封顶；
  - 基础延迟 = 抖动分位部分 + `extraDelayMs`（额外延迟固定叠加，默认 5ms，范围 0~1000ms）；最终延迟 = `max(minDelayMs, 基础延迟)`（最小延迟保底，视频默认 0ms、音频默认 40ms，范围 0~1000ms）；`windowSeconds<=0` 时最终延迟为 `max(minDelayMs, extraDelayMs)`；
  - 配置变化自动清空历史样本（等价于视频旧 `pacingConfigGeneration` 重置）；视频侧仍受后续 `maxSafeDelayNs` 与 AHB 池安全预算钳制。
- 视频侧：`setFramegenPacing` / `nativeSetFramegenPacing` / `FramegenInterceptor.configureFramegenPacing` 新增 `extraDelayMs` 与 `minDelayMs`；`FramegenSettings` 新增 `PREF_DYNAMIC_EXTRA_DELAY_MS`（`seekbar_framegen_dynamic_extra_delay_ms`，默认 5ms）与 `PREF_DYNAMIC_MIN_DELAY_MS`（`seekbar_framegen_dynamic_min_delay_ms`，默认 0ms），`FramegenRuntimeConfig.dynamicExtraDelayMs/dynamicMinDelayMs` 传递给原生；UI 在动态延迟模式下与窗口/分位/最大延迟一起显示。
- 音频侧：
  - 新增 `AudioPacingSettings` 偏好：`list_audio_pacing_mode`（`low_latency` 默认 / `dynamic`）、`seekbar_audio_dynamic_window_s`（30s）、`seekbar_audio_dynamic_percentile`（95）、`seekbar_audio_dynamic_max_delay_ms`（100ms）、`seekbar_audio_dynamic_extra_delay_ms`（5ms）、`seekbar_audio_dynamic_min_delay_ms`（40ms），与视频参数完全独立；`PreferenceConfiguration` 读取并传给 `SmartAudioRenderer`，仅在动态模式下启用缓冲；
  - 音频估算器通过 `MoonBridge.nativeAudioJitterCreate/Update/Reset/Destroy` 调用 moonlight-core 中的共享 `DynamicJitterDelay`，每个播放会话独立实例；
  - `AudioDynamicJitterBuffer` 对 Opus 解码 PCM 与 PCM_S16 直通（字节流转 short）做抗抖队列：native 解码回调入队即返回（避免解码线程被 AudioTrack 阻塞与 40ms backlog 硬丢帧），独立消费线程按目标延迟实时写入下游；欠载/需增加缓冲时写入 1ms 淡出的静音块再重新预缓冲，恢复/丢弃过旧帧后 1ms 淡入衔接，避免硬切破音；缓冲超过目标时按 100ms 间隔最多丢最旧一块以限制延迟增长；AC3/E-AC3 编码直通仅排队与限速丢弃，不注入无效静音帧；
  - 低延迟模式保持原有直通路径零改动；`pauseProcessing/resumeProcessing` 仍仅作用于 Opus `AndroidAudioRenderer`，动态缓冲同步清空/重置；不引入任何音视频同步逻辑。
- 拟真结果（共享算法复刻 + 音频调度模型，5ms 包 / 48kHz 双声道 / 基础网络延迟 40ms）：
  - 视频既有回归：`fg_sim_matrix.py`（固定倍率/自适应 × 固定延迟 0/1/2 × 动态延迟(+5ms)，13 场景 × old_pi/min）无 catchup/brk 回归，动态延迟延迟只比固定 0 帧多约 8ms 且不超池安全预算；`fg_sim_ghost.py` 96 行全部 `newGhost=0/newDrop=0`（含动态延迟）；`fg_sim_highin.py` 动态延迟 30 行全部 `ghost=0/drop=0`，smooth/gapfill 稳态 8.3ms 无同槽；`fg_sim_highin` 与 `fg_sim_catchup` 的动态延迟公式均已同步额外 5ms（`fg_sim_anchor/lateshift` 无动态延迟复刻），`fg_sim_catchup` 的 dyn 行 catchF=45/max=135ms、interpInCatch=0、baseLat 51.8ms 与其他模式一致。
  - 音频弱网拟真（`fg_sim_audio.py`，2400 包≈12s；默认 `min=40ms, extra=5ms`，同时列出 `min=0` 对比）：
    - 稳态 ±2ms：低延迟路径欠载/硬切 178 次 → 默认 `min=40ms` conceal 1 次/硬切 0 次、平均延迟 73.5ms；`min=0,extra=5ms` conceal 3 次、平均延迟 42ms。
    - ±10ms 抖动：低延迟硬切 178 次 → 默认 `min=40ms` conceal 1 次/硬切 0 次、平均延迟 73.5ms；`min=0,extra=5ms` conceal 4 次/延迟 56.5ms；`min=0,extra=0` conceal 5 次 + 1 次 skip。
    - ±20ms 抖动：低延迟硬切 178 次 → 默认 `min=40ms` conceal 1 次/skip 1 次、延迟 72.8ms；`min=0,extra=5ms` conceal 10/skip 20、延迟 64.4ms；`min=0,extra=0` conceal 26/skip 27。
    - 60ms 周期断档：低延迟 Opus 路径欠载 196 + 40ms 门限硬丢 18（硬切 214 次），PCM 直通欠载 178 → 默认 `min=40ms` conceal 8 次/skip 12 次/硬切 0 次，延迟 P95 97ms；`min=0,extra=5ms` conceal 10 次/skip 35 次、延迟 P95 96ms。
    - 120ms 周期断档：低延迟 Opus 硬切 374 次（含 gateDrop 98），PCM 直通硬切 178 次且延迟 P95 165.5ms → 默认 `min=40ms` conceal 7 次/skip 35 次、延迟 P95 157ms；`min=0,extra=5ms` conceal 9 次/skip 125 次、延迟 P95 71ms。
    - 5 包突发扎堆（每 400ms）：低延迟硬切 181 次 → 默认 `min=40ms` conceal 1 次/skip 0 次、延迟 73.5ms；`min=0,extra=5ms` conceal 33 次/skip 39 次、延迟 65.7ms。
    - 混合弱网（±12ms + 80ms 断档 + 突发）：低延迟 Opus 硬切 307 次、PCM 硬切 181 次 → 默认 `min=40ms` conceal 8 次/skip 35 次/硬切 0 次，延迟 P95 127ms；`min=0,extra=5ms` conceal 13 次/skip 38 次，延迟 P95 126ms。
  - 结论：动态延迟在所有弱网场景把硬欠载/硬丢帧造成的爆音风险降为 0（全部经 1ms 淡入淡出衔接）；音频默认 40ms 最小延迟保底显著降低常见抖动/低频突发下的 conceal/skip（稳态/±10ms/突发仅 1 次），代价是比 `min=0` 平均多约 15~31ms 延迟；视频默认 `min=0ms`，行为与上一版等价。

## 2. 约束与不变量

- 输出槽位映射必须严格单调：同一 vsync 槽位只保留最新帧；连续输出内容周期应等于 `1e9 / presentationFps`。
- 节奏延迟（固定/动态）和锚点前瞻必须小于 AHB 池回收周期；任何等待都必须有界。
- 锚点在前瞻超过预算或输入间隔估计修正时必须可自愈，禁止把 100ms 级错误 lead 永久固化。
- 真实帧与插帧的内容时间戳、Frayxel 插值相位必须来自同一时间轴，禁止一个用网格一个用原始 PTS。
- 0 帧缓冲的目标是“最低延迟 + 重同步”，但不能因采集侧静默丢突发帧而放大卡顿。
- AHB 租约只能在 `ASurfaceTransaction` 的 OnComplete（buffer 真正释放）之后释放；禁止在 OnCommit 提前释放后让生产者重写。
- 0/1/2 帧输入抖动缓冲只允许平移输出 `desiredPresentTime`，不得改变输入给 Frayxel 的帧序列/相位/内容时间戳。
- 池容量必须覆盖“present lead + OnComplete 回调延迟”：1080p 及以下 interp 16 槽（按需增长）、real 6 槽；`maxSafeDelayNs` 余量扣 2 个输出周期，且**节奏延迟 + 迟到平移总量**都必须限制在该安全预算内，禁止只限幅 pacingDelay 而忽略 lateShift。
- 抓帧/消费耗时：1080p 30~60fps 输入、3~4× 插帧时每 job 应稳定低于输入周期 25ms。
- 插帧采集激活时（解码输出 Surface = ImageReader），Image timestamp 必须来自内容节奏（host PTS 经 `FramegenPtsClock` 最小偏移映射，禁止使用会慢漂移的 PI 积分偏移）；非插帧直出路径不受此约束。
- 开启插帧后串流帧间隔保持强制最低延迟；Balanced 量化释放会增加延迟/丢帧且不解决输入断档，不要切换。
- host PTS 映射下，输出排期目标落后到最小呈现边界时必须平移输出 PTS 时间轴（按 vsync 整数倍），禁止把同一帧的多个输出分别钳到同一 vsync 造成同槽覆盖跳变。
- 自适应模式 resync 只能由映射内容时间间隔超预算或输出积压超预算触发；到达迟到必须先走迟到时间轴平移，禁止再按到达间隔清队列/重置网格。
- “插帧增强”是帧生成总开关；帧生成模式（固定倍率/自适应目标帧率）只决定倍率策略，关闭总开关时不得启动插帧、不得锁定串流帧节奏。
- 高输入旁路只抑制插帧生成，真实帧仍必须走 PTS 网格/锚点/节奏延迟与迟到平移；只有断流追赶模式才允许跳过排期立即上屏。
- 自适应 PTS 模式下高输入旁路仅在 `buildAdaptivePtsPlan` 出现网格缺口（`interpCount>0`）时补帧，正常 120fps 输入保持 `interpCount=0`；固定倍率旁路与 `slowCooldown` 仍禁止插帧。

## 3. 设备日志必看指标

- `stage3.3c: pacing summary(surface)`：`postInt/contentInt avg` 应≈8.33ms；`max` 不应反复出现 40ms+；`releaseLag` 应在 1 个 vsync 左右，不能持续大于 2 个输出周期。
- `AHB reuse wait` / `still leased` / `all realOutput slots busy` / `interpOutput acquire timeout`：应极少或为 0。
- `interpOutput AHB pool slots=12`、`realOutput` 6 槽生效（异步启动无降级日志）。
- `same-slot queue/surface drop`：应极少；频繁说明槽位映射或锚点有跳变。
- `late timeline shift`：只在真实到达断档超过排期余量时出现；0 帧稳态不应每几秒连续出现，否则检查映射时间是否慢漂移。
- `pacing re-anchor` / `pacing delay capped`：不应隔帧刷屏。
- `Frayxel cadence break`：次数应与真实源端断流对应，不应每数秒一次。
- `Frayxel async consumer job`：`fence/retire/interp/real` 总耗时不能逼近输入周期。
- `Frayxel stream ready`：确认 `mult`、`interpCap`、`async=1` 符合预期，且无 NPU 相关启动。
- `FramegenLinkDiag`（每秒一行）：同时间线对比 `rtt` 与 `enetAckProc/enetSched`、`workerQ`、`gpuFence`、`upscale`；卡顿秒若只有 `rtt` 飙升而其余指标正常，判为外部网络/对端问题；若 `enetSched/Proc` 高判为控制线程调度/锁竞争；若 `workerQ/gpuFence/upscale` 高判为插帧消费/GPU 链路问题。
- `Frayxel catchup enter/exit`：1s 级断流/突发积压时应出现 enter，随后短暂只输出真实帧（无 `interp-up`），追平后 exit 并恢复插帧；若长时间停在追赶或始终不退出，检查映射时间与到达时间滞后。

## 4. 每次拟真必过清单

**强制矩阵：每次修改善用路径后，必须同时覆盖下列全部模式，缺一不可**：
- 固定倍率（至少 3×）
- 自适应帧率（自适应 PTS 模式）
- 固定延迟 0 / 1 / 2 帧
- 动态延迟（按到达抖动窗口分位）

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
4. **0 / 1 / 2 帧固定延迟 + 动态延迟（固定倍率与自适应帧率都要跑）**
   - 输入给 Frayxel 的 plan（帧序列、phases、interpContentNs、generations）与 0 帧逐帧一致；
   - 延迟生效但不得超过池安全上限（修复后 1080p cap≈48.67ms，1 帧=25ms）；
   - 不得出现 `realOutput` 租约超时、丢输入帧或 `interpOutput` 跳过；
   - 复用余量（下一次写入相对上一帧 OnComplete 释放）应 >1 个输入周期，至少 >2 个 vsync；
   - 缓冲 0/1/2 的输出内容时间轴一致，仅整体平移；
   - 动态延迟只在有 late 样本时抬升，最大值受窗口分位与 AHB 池 cap 限制；
   - 0 帧在任何模式下不得出现连续多次 `late timeline shift`（每次平移最多一次，否则说明映射时间在慢漂移）。
5. **突发到达（25ms 均匀 PTS，一次到达 3 帧）**
   - 所有帧必须按原顺序保留（有界 FIFO），溢出必须记录 `Framegen input queue full` 日志和 PTS；
   - 不得触发 cadence break 清空 + 重锚。
6. **慢帧 / 重同步**
   - 单个 60~100ms 缺口不得导致持续重锚或队列雪崩；
   - 恢复后 `postInt/contentInt` 回到 8.33ms。
7. **AHB 鬼影 / 池安全拟真（必跑）**
   - 模型至少覆盖：`desiredPresent` latch、`[latch, latch+vsync]` 显示扫描窗口、OnComplete 在 latch 释放 lease、cursor 轮转取槽/池上限等待/按 `delay+lateShift` 预扩容；
   - 在稳态、启动积压、连续 40~90ms 断档/迟到平移场景下，固定倍率/自适应 × 固定延迟 0/1/2 × 动态延迟全部模式 ghost 事件必须为 0；
   - 同时验证总有效延迟 `pacingDelay + lateShift ≤ maxSafeDelayNs`（1080p 池上限 16/6 时约 82ms），超出时必须 capped 而不是继续平移。
8. **1s 断流 + 瞬间 1s 突发帧（必跑）**
   - 模拟 1s 收不到数据、随后瞬间收到 1s 量（约 40 帧）大量帧，覆盖固定/自适应 × 固定延迟 0/1/2 × 动态延迟；
   - 期望：积压期间进入追赶模式且不生成插帧（`interpInCatch=0`）；真实帧按最早可呈现 vsync 快速消费、同槽保留最新；延迟在 ~150ms 内追平回基线，且不通过迟到平移把基线延迟永久抬高（`shifts=0`）；追平后插帧/真实帧输出比恢复正常（~2:1），无长时间冻结或持续同槽覆盖。
9. **编译与打包**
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
