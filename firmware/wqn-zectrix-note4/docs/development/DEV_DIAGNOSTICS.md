# Dev 诊断菜单规范（DEV_DIAGNOSTICS）

> 状态：已批准的实施规范。本文档是 Dev 菜单的唯一结构定义：新增调试信息必须进本文档列出的既有详情；要加第七项菜单，先改本文档再改代码。

> 2026-10-18：按用户确认的设置 HTML 重写视觉。Dev 仍是六项，只读边界与同步诊断的唯一动作保持；列表改为五行滚动窗口，详情改为全页，取消常驻底部操作说明。固件改动及验证见 `SETTINGS_UI_REWRITE.md`。本次没有修改持久化事务、配网 owner 或关机协议。

## 1. 目的与范围

固件仍在开发阶段。Dev 菜单是设置页「开发者选项」进入的**二级菜单**，用于回答高频问题：

1. **这台设备跑的是哪个构建、为什么重启的**（Dev 信息）；
2. **同步为什么失败、卡在哪个域**（同步诊断）；
3. **最近发生过哪些错误**（错误记录）；
4. **电量/存储的原始数字是多少**（电量原始、存储详情；两者原本平铺在一级）；
5. **睡眠为什么没进去**（电源睡眠诊断）。

**常规诊断边界**。除 §4.2 同步诊断的「双击确认重下词库包」外，常规诊断均为只读。无其它写操作、无其它危险动作、无自动刷新、不做 `esp_log` vprintf 全量捕获、不触碰 persist-worker 事务协议。要加可写操作时先扩展本文档（该动作是 2026-10-04 首个例外，动因是 HIL 需要可复现的多 MB 包写负载）。

## 2. 配置与发布策略

- 新 Kconfig 开关：`CONFIG_WQN_DEV_MENU_ENABLE`（`main/Kconfig.projbuild`，`depends on WQN_EPD_UI_ENABLE`，**default n**）。
- 门控语义：开关**只门控设置页一级的「开发者选项」入口行**（`#if` 预处理器裁剪；二级六行随之不可达）；错误捕获（`RecordError`）**常开编译**，发布固件同样保留——失败路径才执行，旧文本环约占 0.8KB 普通 RAM；第十一批另加固定预算的 RTC 数字摘要，见 §5 与批次记录。
- 发布保障：default n + `../release/RELEASE_CHECKLIST.md` §1 校验步（记录的 sdkconfig 中 `# CONFIG_WQN_DEV_MENU_ENABLE is not set`）。开发机用 menuconfig 打开（写入 gitignored 的 `sdkconfig`，不进版本库）。
- `sdkconfig.ai-local.defaults` 中保留注释行 `# CONFIG_WQN_DEV_MENU_ENABLE is not set`（照 `WQN_AI_AUDIO_SELFTEST_ENABLE` 先例），显式文档化 off 态。

## 3. 入口结构一览

设置页一级在「关于设备」（原「固件版本」项）之后、「恢复出厂」之前插入**一行**入口（`ui/page_settings.cpp`）：

| 一级行 | 标题 | 值列 | 动作 |
|---|---|---|---|
| +1 | 开发者选项 | `诊断与记录` | 进入二级列表（`SettingsView::kDev`）；其中「同步诊断」有一个动作，见 §4.2 |

确认该行进入二级列表。默认六项、五行可见，焦点带动窗口滚动。

| 二级行 | 标题 | 主要数据 | 对话框 | 内容 |
|---|---|---|---|---|
| 1 | 构建与运行信息 | 详情中显示 | `kDevInfo` | 构建标识、复位原因、运行时长、堆/PSRAM（§4.1） |
| 2 | 同步诊断 | 上轮结果 | `kDevSync` | 同步计数、三内容域与三 outbox 的 phase/重试/last_error（§4.2） |
| 3 | 错误记录 | N 条 | `kDevErrors` | `error_recorder` 环形缓冲最近 6 条（§4.3） |
| 4 | 电量原始 | battery_mv | `kBattery` | adc_raw / adc_mv / battery_mv / percent / 充电标志 / 拟合公式（§4.4，原一级「电量详情」对话框） |
| 5 | 存储详情 | NVS used/total | `kStorage` | Flash、内容同步 revision、NVS 条目、PSRAM（§4.5，原一级「存储详情」行） |
| 6 | 电源睡眠诊断 | N 条 | `kSleepDiag` | `sleep_diagnostics` RTC 环最近 6 条（§4.6） |

一级「电量」行保留用户可见的百分比，确认打开独立 `kBatterySummary`，只展示电量与充电状态；原始数字与公式仍在二级 `kBattery`。一级「关于设备」打开 `kAbout`，品牌为 W 图标 + `rongNoteBook`、型号 Note4，版本来自真实构建。

**导航**：上下移动 `dev_selected`（环绕），确认打开对应的对话框，**长按确认返回一级**（一级长按确认仍是回首页）。常规对话框除 §4.2 外均为只读。开启独立实验开关后，列表末尾增加 `Gray16 Animation Test`。

**为什么是二级而不是平铺**：一级已有 12 行（「AI 回复时翻页」加入后），而 dev 信息还在增长（电源睡眠诊断是第六项），平铺会把「恢复出厂」「关机」推得更远；二级把 dev 信息收敛到一屏，且门控只需挡住一行入口。

**实现形态**：二级仍是 `SettingsAppState.view` 切换的同屏行列表，不新增 `UiScreen`，不改变顶级导航环、深睡屏幕恢复白名单或设置页睡眠策略。`kConfig` / `kSelection` 先合成完整 400×300 帧，再走原 display owner 的稳定区域刷新策略；`kSettingsContentRect` 现覆盖全页，标题随视图更新，方向由页头「设置 / 开发者」表达。面板实际脏区与波形仍由既有 display service 决定，完整帧合成不等于每次强制全刷。

**扩展规则**：新的调试信息一律加进这六个详情之一（数据面进 `SettingsDiagnosticsSnapshot` + `UpdateSettingsDiagnostics`，登记 `FrameSignature`）。要加第七项，必须先修订本文档并说明现有六类无法容纳的原因；列表已有五行滚动窗口。

五个详情（`kBattery/kStorage/kDevInfo/kDevErrors/kSleepDiag`）沿用只读模式：确认（短按或长按）关闭，Up/Down 无操作，无滚动，快照在打开时取一次。`kDevSync` 单独处理：长按确认关闭；单击等待驱动的 300ms 双击窗口后返回，双击确认请求重下词库包。超时在 UI 输入队列排空后处理，保留生产时间内已排队的第二击。该动作同样受 Prepare/reserve/apply 持久化窗口保护。驻留设置页仍由既有 60s 状态重载被动更新，重载不重置正在浏览的单选候选。

**新增可见状态必须登记**：`view` 与 `dev_selected` 已进 `FrameSignature`；以后再加二级状态同理，否则 dedup 会吞掉重绘。

## 4. 对话框字段清单（v1）

### 4.1 Dev 信息（`kDevInfo`，≤7 行，内容带 y88..218）

- 固件版本 `WQN_FIRMWARE_VERSION` + 提交 `WQN_GIT_COMMIT`（含 `-dirty` 后缀）+ 配置期构建时间；
- 上次复位原因（`esp_reset_reason()` + `wqn::ResetReasonToString`，从 `main/diagnostics.cpp` 暴露）；
- 运行时长（`esp_timer_get_time()` 格式化为 h/m）；
- 内部堆 free / 最小剩余（`heap_caps_get_free_size` / `heap_caps_get_minimum_free_size`，`MALLOC_CAP_INTERNAL`，照 `LogAiMemory` 惯例）；
- PSRAM free / total（`SettingsDiagnosticsSnapshot` 既有字段）。

### 4.2 同步诊断（`kDevSync`，7 行）

- 上轮结果 + 成功/部分/失败计数 + `SyncSnapshot.status`；
- 词包 / 笔记 / 错题：`SyncContentPhase` 标签 + 重试次数 + `last_error`；
- 词箱 / 笔箱 / 题箱 outbox：`SyncOutboxPhase` 标签 + 重试次数 + `last_error`。

phase 标签 helper 放 `ui/diagnostics.cpp`（照 `OnlineSyncStatusLabel` 风格）。超宽用 `DrawClippedText` 截断。

**本对话框是全菜单唯一能执行动作的对话框：双击确认 = 重下词库包。**

- 动作内容（`ui_input.cpp` `RequestWordPackRedownload`，三个既有调用，无测试专用分支）：
  1. `wqn::InvalidateWordPackManifest()` 只使 manifest 失效 → `!had_local_manifest`；包文件由 bulk lane 处理，不在 UI 线程全量清理；
  2. `wqn::services::RequestContentRefresh(kWordPacks)` 置内容相 pending 并叫醒 sync task；
  3. `QueueWordReviewRefresh()` claim 刷新票据并排 bulk lane 的 `kPackSync`——与词页进屏时同一个调用。
- **为什么需要它**：健康设备上没有任何生产路径能按需造出多 MB 包写负载。词页只在 `cloud_sync_requested`（本地无 manifest / 包错误 / 无词可学）为真时才同步；`RequestSyncNow` 走 full sync 且只在服务端 revision 更新时才真正收敛；`RequestContentRefresh` 也只能在 claim 层绕过 revision 门，manifest 不变时仍走「词库无变更」分支、不下载包体。C.2 HIL 判据（测量 foreground cursor 写在包写进行中的 `queue_wait_ms`）因此无法运行。
- **为什么是双击而非长按**：长按确认在这套设置树里是「离开/返回」的通用手势（一级回首页、二级回一级），拿它触发一个会丢弃已下载内容的动作既违背惯例又易误触。双击确认在设置树里空闲（仅 AI 页用于状态栏编辑），且是刻意手势，适合破坏性动作。
- **操作序列**：开发者选项 → 同步诊断 → 双击确认 → notice「已重下词库包，去词页看」→ 去词页开始答题，包在后台全量重下。
- 动作打 `dev: word pack redownload requested`，包文件的清理由后续 bulk lane 负责；HIL 应区分请求已提交与实际下载 / 安装完成。
- 只影响词包内容相；同步轮次的其它部分不变。

### 4.3 错误记录（`kDevErrors`，≤6 行）

`CopyRecentErrors` 拷出的最近 6 条，每条一行：`HH:MM [tag] 消息`；时间不可信（`< kMinReasonableUnixTime`，照 `ui/clock.cpp` 先例）时显示 `up+Xm`。空态显示「暂无错误记录」。

### 4.4 电量原始（`kBattery`，原一级「电量详情」对话框）

adc_raw、adc_mv、battery_mv、percent、charging/full 标志，以及电压拟合公式 `(-V^2+9016V-19189000)/10000`。一级「电量」行只显示百分比。

### 4.5 存储详情（`kStorage`，原一级「存储详情」行）

Flash 大小、三内容域同步 revision、NVS 条目（带进度条）、PSRAM used（带进度条）与 free。

### 4.6 电源睡眠诊断（`kSleepDiag`，≤6 行）

`wqn::runtime::CopySleepDiagnosticEntries` 从 RTC slow memory 环拷出的最近 6 条，每条一行：`HH:MM [kind] reason`；`wall_time_sec` 不可信时退回 `up+Xm`。kind 标签（启动/策略/准入受阻/唤醒计划/回滚/提交）由 `ui/diagnostics.cpp` 的 `SleepEventKindLabel` 给出。空态显示「暂无睡眠记录」。

打开这个对话框**同时**调用 `RequestSleepDiagnosticsDump()`：coordinator 下一个 tick 把完整 64 条打到日志。屏上 6 条是电池下的唯一读法；日志版只在插 USB 时有用，且必须用 `deploy.bat` / `scripts\monitor_serial.bat` —— `idf.py monitor` 的 `USB_UART_CHIP_RESET` 会毁掉 RTC slow memory。

## 5. error_recorder 模块契约

新模块 `main/error_recorder.h/.cpp`（namespace `wqn`，登记 `main/CMakeLists.txt` SRCS；**不放 `ui/`**——它被各服务调用，且 `ui/` 受 M8 禁 driver 头 glob 约束）。

```cpp
struct ErrorRecord {
    uint32_t seq = 0;        // 全局单调递增；0 表示空槽
    int64_t  unix_sec = 0;   // 记录时刻 time(nullptr)
    int64_t  uptime_ms = 0;  // 记录时刻 esp_timer_get_time()/1000
    char     tag[12] = {};   // 子系统短标签，见下表
    char     msg[64] = {};   // 一句话原因（esp_err_to_name / 服务端 error_code）
};
constexpr size_t kErrorRecordDepth = 8;

// 仅任务上下文调用（当前无 ISR 调用方）。不分配、不阻塞（自旋锁）、不递归打日志。
void RecordError(const char* tag, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
// 拷出最近 min(cap, 已有条数) 条，按 seq 从旧到新排序。仅 UI 任务调用。
size_t CopyRecentErrors(ErrorRecord* out, size_t cap);
```

**并发模型**：专用 `portMUX_TYPE` 自旋锁 + 整环拷贝，**照抄 `GetSyncSnapshot` 先例**（`sync_service.cpp`）。格式化（`vsnprintf` 到任务栈缓冲）在锁外完成，锁内只做定长拷贝与 `++seq`。

**数字故障摘要**（第十一批）：旧文本环锁释放后，RecordError 将固定 domain 与“错误码未知”写入四条 RTC 数字报告；消息/tag 原文不保留。启动阶段、存储恢复和事务失败另有明确错误码及 operation/generation。双副本、CRC、720 B RTC 与 360 B RAM cache 的预算及保留边界见 [第十一批记录](../engineering/RELIABILITY_BATCH_11.md)。启动及既有睡眠诊断导出附带 `FAULT:boot` / `FAULT:record`；错误详情 UI 仍显示原八条 RAM 文本环的快照。录制不写 Flash、不新增采样任务，物理保留与时间开销仍需设备验证。

**tag 约定**（≤11 字符）：`persist`、`sync`、`cloud`、`audio`、`audio_cap`、`audio_play`、`ai`、`provision`、`rtc`、`storage`、`ui`。

**v1 埋点清单**（各一行 `RecordError(...)` + `// [dev-diag]` 热点标签；同步的 content/outbox 路径**不埋**——`last_error` 已随快照发布）：

| 位置 | 捕获内容 |
|---|---|
| `ui/persist_worker.cpp` `PersistWorkerTask` 命令结果非 ESP_OK | 各域持久化保存失败（一处覆盖全部域） |
| `services/sync_service.cpp` 控制面整轮结束为失败分支 | 整轮同步失败原因（快照未覆盖的缺口） |
| `audio_capture.cpp` 初始化失败 / 1.92MB PSRAM 预留失败 / 握手超时 | 录音链路故障 |
| `services/audio_service.cpp` I2C/ES8311/I2S 创建失败 | 音频硬件故障 |
| `audio_player.cpp` DAC 初始化失败 / I2S 写失败 | 播放链路故障 |
| `ai_session.cpp` 录音启动失败 / AI 请求失败 / worker 卡死上报 | AI 会话故障 |
| `provision_manager.cpp` 凭证保存失败 / portal 启动失败 | 配网故障（状态机原子量会丢原因细节） |
| `pcf8563.cpp` 时钟完整性丢失（VL 位）/ 写校验失败 | 墙钟不可信 |
| `device_ui.cpp` 按键初始化/任务启动/EPD 初始化失败 | UI 底座故障 |

## 6. 纪律基线（所有 Dev 菜单代码必须遵守）

1. **所有权**：不新增任务、队列、信号量；不动态分配。跨任务发布的数据一律定长 char 数组 POD（照 `SyncSnapshot` / `ConnectivitySnapshot.active_ssid` 先例）；`std::string` 仅限 UI 任务私有的 `SettingsAppState` / 快照结构（照 `SettingsDiagnosticsSnapshot` 既有 5 个 string 字段先例）。
2. **生命周期**：错误环与全部模块状态为静态存储期，无 init/teardown 顺序依赖；快照在对话框打开时按值拷贝，UI 状态不持有任何指向服务层对象的指针/引用。
3. **并发**：短临界区用 `portMUX_TYPE` 自旋锁（照 `GetSyncSnapshot`）；**不用**阻塞互斥锁；载荷先备好、锁内只拷贝（AGENTS.md §4.7）。
4. **墨水屏**：使用 `page_settings.cpp` 的原生字号文字、细线列表和参数绘制辅助函数，不恢复旧中央弹框与底部操作栏；CPU 绘制经 display service，刷新保留既有 kConfig/kSelection 语义，不新增 RefreshSchedule。可见新字段必须登记进 `FrameSignature`（`ui/ui_refresh.cpp` settings 段），包括有效性、容量变化、勾选值与词库可见窗口，否则重载后 dedup 会吞帧。
5. **构建门禁**：新 .cpp 登记 SRCS；每次构建必须 0 警告 + `wqn_architecture_check`（M8）通过；条件编译用裸 `#if CONFIG_WQN_...`（仓库主流风格），整文件门控照 `audio_selftest.cpp` 先例。
6. **行索引单源**：`kSettingsItemCount`、`kDevItemCount` 与各行索引常量（`kSettingsRow*`、`kDevRow*`）唯一存在于 `ui_model.h`（namespace `wqn`），`ui_internal.h` 引用之；任何代码不得再硬编码行号字面量（`ui_model.cpp` 的 `ClampUiSelection`/`HandleUiInput` 历史上硬编码 9 是本规范的由来）。`ClampUiSelection` 必须钳制 `dev_selected`，并在 flag 关闭时强制 `view = kRoot`。

## 7. 验证流程

1. **双配置构建**：default n（发布等价，Dev 行不可见）与 sdkconfig 置 y（六项可达）都要 0 警告 + M8 通过；对比 bin 大小并记录。
2. **上机冒烟**（需硬件）：逐个进入六个详情并确认关闭；制造一次可观测失败验证错误记录；驻留设置页 ≥60s 验证候选不跳动、数据重绘、无吞帧或残影。
3. **发布演练**：按 `../release/RELEASE_CHECKLIST.md` 走一遍 §1 的 flag 校验步。

## 8. 已知局限（有意为之）

- `WQN_GIT_COMMIT` / 构建时间为 **configure 期快照**：同一构建目录内 commit 后需重新 configure 才刷新；拿不到 git 时回退 `"unknown"`。
- 八条文本错误环重启即失；四条数字摘要可在符合策略且 RTC 内容有效的软件/深睡等复位后恢复，USB/冷/低压等重置保守重建。不承诺掉电保留，也不替代 panic 调用栈，精确边界见第十一批记录。
- 电源睡眠诊断屏上只显示最近 6 条，完整 64 条要靠 USB 日志（见 §4.6）；环本身跨深睡保留，但 `USB_UART_CHIP_RESET` 会清空 RTC slow memory。
- `WQN_FIRMWARE_VERSION` 保持手写、**不掺 hash**：它进同步 `image_id`（`sync_service.cpp`）与刷新签名（`ui/ui_refresh.cpp`），每次提交变化会污染这两处。

2026-10-18 真机布局反馈修正：开发者列表随设置列表统一为 10px 外边距、原生 20px 主文字、36px 行距，五行滚动与六类诊断保持。状态栏使用全宽 y=27 的公共坐标，图标 y=6，右边距 10px；未新增底部操作说明栏。详情中的真实数据与输入语义保持。

## 9. B5 存储采集与 RAM 诊断对照

第十二批复用设置页面已有 `ReadStorageCapacitySnapshot()` 查询，输出
`STORAGE:capacity query_start_us=... query_end_us=... total_bytes=... used_bytes=... result=...`。
没有增加容量查询频率、事务后扫描或菜单行。两个时间来自 esp_timer，只描述该次查询；
并发写入、观测间隔和查询失败必须保留为缺口，不能推算整段占用率。

启动或「电源睡眠诊断」导出的 `FAULT:boot` 追加 `mem_diag=0/1`。中途挂接 no-reset
monitor 后，先请求该导出，等身份头出现，再打开存储详情取得之后的容量观测。
正常设置快照更新也会产生日志；这是日志/格式化开销，不能称为零成本。

`scripts/analyze_storage_log.py` 按文件、观测到的 boot、build 与开关保守切段，输出
JSON/CSV 和各存储 owner 的 queue/exec/样本数/结果；缺身份片段保持未知。
完整规则、分位数报告门槛、同板 RAM 诊断开/关构建和设备测量矩阵见
[第十二批记录](../engineering/RELIABILITY_BATCH_12.md)。关闭 RAM 诊断时，历史导出
不再提供内存样本；RTC 故障摘要与既有电源诊断导出仍保留。

## Gray16 Animation Test

实验构建同时开启 `CONFIG_WQN_DEV_MENU_ENABLE`、
`CONFIG_WQN_EPD_LOCAL_PARTIAL_ENABLE` 和 `CONFIG_WQN_GRAY16_TEST_ENABLE`。
最后一项默认关闭。进入 **设置 → 开发者选项 → Gray16 Animation Test**。
上下键选模式，等测试卡显示后短按确认，长按确认返回。每组先做一次
真实黑白全刷以重建白色测试窗。测量完成后保留结果画面。回白实验的下一次短按
继续当前组，其余模式重新建立底图。
同一时间只受理一组，30 秒截止时间约束新驱动轮次的启动，已经触发的轮次等 BUSY
释放或到达该轮超时。

| 模式 | 黑白底图之后的刷新 | 像素负载 |
| --- | --- | --- |
| Full Gray16 | OTP 白底＋五次全屏外部波形 | 白底及每轮各 30,000 B |
| Full Single Pass | OTP 白底＋一次全屏外部波形 | 白底及单轮各 30,000 B |
| Full RAM / Hold Outside | 一次全屏外部波形，窗外编码为 hold | 30,000 B |
| Local Single Pass | 一次外部波形，设置 `0x83` 后只写测试窗 | 192 B |
| Monochrome Dither | 一次黑白局刷，测试窗采用有序抖动 | 192 B |
| Mono White Reset Control | OTP 局刷将前三格刷黑，再用同一个窗口回白 | 每阶段 192 B |
| Local White Reset | 单轮局部灰阶，再用 OTP 局刷将前三格回白 | 每阶段 192 B |

### 台架检查

1. 用现有无复位串口监视器保存原始日志。每个模式手动运行 3 次，按 `gray16_test`
   的 `run=` 对应结果。先比两种全屏模式，再比 **Full RAM / Hold Outside** 和
   **Local Single Pass**。后两组共用同一 LUT 和窗内编码。
2. 检查 `stage=lut-…` 的 `pixel_tx_bytes`。局部单轮应为 192 B，全屏各轮应为
   30,000 B。该字段只累加 SPI 驱动报告成功的像素数据发送，另一字段
   `spi_tx_bytes_total` 还包含命令和配置数据。两者都反映主机端传输。
   `op=DRF busy_low_seen=1` 表示固件采到了 BUSY 低电平。结合 `exit`、
   `drf_to_poll_end_us`、`busy_wait_ms` 和 `result` 对比刷新时长、释放和超时。
   时间基于固件轮询，逻辑分析仪为可选的精确测量。
3. 在底图待呈现时连按确认，在全屏五轮中途切换模式或长按退出。看日志的 `reason`、
   后续 LUT 轮次以及 `event=normal-frame`。后者按 `run` 记录普通页面 revision、
   `restored=1` 对应的一次长按处理到黑白帧完成的时长，以及失败结果。
   同时记录内部堆、DMA 最大连续块、PSRAM、Owner 栈水位及有无看门狗或复位。
4. 画面检查只需覆盖光学现象。固定手机和光源，有条件时锁定曝光。各拍一次
   **Full RAM / Hold Outside** 和 **Local Single Pass**，从按确认录到灰阶稳定。
   窗口是 `x184..215 y128..151`，从左上到右下为 Level 0、5、10、15。
   保留窗内、边框和窗外文字，视频可用来检查灰阶起伏、窗外闪动和残影。
   若测电流，分开记录黑白底图、外部波形和恢复三段的用电。
5. 回归关于页 Logo、普通局刷、休眠及唤醒。30／60／300 秒连续驱动需要另外的
   台架验证。

### 局部回白对照

1. 先选 **Mono White Reset Control**。短按一次确认，等前三格刷黑、右下格仍白且
   画面稳定。再短按一次确认，等前三格回白。该组提供已知黑到白的对照。
2. 再选 **Local White Reset**。第一次短按确认后，等四格稳定，从左上到右下应呈现
   Level 0、5、10、15。第二次短按确认触发 OTP 局部回白。前三格使用驱动码
   `01`，右下的白格使用 `11`。这一轮的结果用于判断灰态能否恢复成可重复使用的白底。
3. 若第一轮画面回白正常，可继续短按，交替执行绘制、回白。在相同测试卡上最多
   手动验证三轮。每组限 60 秒，超时后短按会从黑白底图重新开始。切换模式或长按确认
   终止当前组。若已发出刷新命令，当前轮次先等待 BUSY 释放或超时，
   随后由显示所有者恢复普通页面。
4. 保留原始串口日志。一组内 `series` 应相同，`cycle` 从 1 递增。
   `stage=mono-baseline` 只在开组时出现。随后检查 `stage=otp-local-black`、
   `stage=lut-1/1` 或 `stage=otp-local-white` 的 `pixel_tx_bytes=192`，
   并查看 `op=DRF`、`result`、`terminal` 及退出后的
   `event=normal-frame restored=1`。此前如果出现超时、驱动错误或新显示帧，
   当前组停止。串口可提供时序、传输量和恢复证据。
5. 固定相机与光源，录一次黑白对照和一次灰阶试验。保留回白前后的四格、窗框和
   窗外文字，曝光尽量锁定。用每格内部的中位亮度检查残影，取黑白对照的亮度差作参考。
   第一轮建议以各格回到同一帧白参考的差值不超过黑白跨度的 5% 为初筛标准。
   第 2、3 轮对比再次绘得的灰阶和回白后的残影。窗外闪动和光学残影以视频为准。
