<h1 align="center">WQN NOTE 4</h1>

<p align="center">
  <img src="./assets/readme/hero.webp" alt="WQN NOTE 4" width="100%">
</p>

<p align="center">
  <a href="https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/stargazers"><img src="https://img.shields.io/github/stars/helemazuba-boop/wqn-zectrix-note4-firmware?style=flat&amp;logo=github" alt="GitHub Stars"></a>
  <a href="https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/releases/latest"><img src="https://img.shields.io/github/v/release/helemazuba-boop/wqn-zectrix-note4-firmware?style=flat&amp;color=4c9b63" alt="Latest release"></a>
  <a href="https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/releases"><img src="https://img.shields.io/github/downloads/helemazuba-boop/wqn-zectrix-note4-firmware/total?style=flat&amp;color=007ec6" alt="Release asset downloads"></a>
  <a href="https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware"><img src="https://img.shields.io/github/license/helemazuba-boop/wqn-zectrix-note4-firmware?style=flat&amp;color=007ec6" alt="License"></a>
</p>

<p align="center">
  <img src="./assets/readme/badges/idf.svg" alt="ESP-IDF 5.5.6">
  <img src="./assets/readme/badges/mcu.svg" alt="MCU ESP32-S3">
  <img src="./assets/readme/badges/epaper.svg" alt="E-paper 400×300">
</p>

<p align="center">
  <strong>为校内学习场景设计的开源墨水屏学习终端。</strong>
</p>

<p align="center">
  <a href="https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/releases/latest">下载固件</a> · <a href="https://github.com/helemazuba-boop/Wrong-Question-Notebook">WQN Cloud</a> · <a href="https://wqn.helema.cn">WQN Web</a> · <a href="https://github.com/helemazuba-boop/WQN-Knowledge-Registry">Knowledge Registry</a>
</p>

<p align="center">
  简体中文 · <a href="./README.en.md">English</a>
</p>

---

## 介绍 WQN NOTE 4

WQN NOTE 4 是 WQN 针对中国学校普遍限制学生携带电子产品这一现实情况所设计的解决方案。

在实际学习中，我们发现，许多数字化学习工具虽然能够为学生提供帮助，但由于使用场景的限制，难以真正融入学生在校内的日常学习。

在对老师及学校管理者的调研中，我们收集了有关电子设备辅助学习的意见，并以此作为设计 WQN NOTE 4 的参考。

我们希望在尽可能不影响正常学习秩序的前提下，通过一台专用学习设备，将 WQN 的部分学习能力带入校内。

WQN NOTE 4 目前基于 Zectrix Note 4 开发，采用 ESP32-S3 与电子墨水屏，并通过 WQN Cloud 提供学习数据同步、复习调度及 AI 服务。

它并不是一台通用智能设备，也不尝试在有限的硬件资源上复制完整的 WQN Web。

**WQN NOTE 4 没有，也不会有娱乐功能。**

有关 WQN 的设计思想、错题系统、学习调度及云端功能，请参阅 [WQN Cloud 仓库](https://github.com/helemazuba-boop/Wrong-Question-Notebook)。

---

## WQN NOTE 4 的主要功能

> 下文设备渲染图使用固件原生绘制函数导出的测试帧缓冲合成，展示数据为示例，并非实机拍摄。

### 01 — 首页

<p align="center">
  <img src="./assets/readme/home.webp" alt="WQN NOTE 4 首页" width="420">
</p>

WQN NOTE 4 的首页显示当前时间、日期、AI 状态及学习任务。

用户可以在首页快速了解当前的学习安排与设备状态，并通过按键进入其他学习功能。

### 02 — 时间

WQN NOTE 4 提供独立的时间管理页面。

用户可以通过上下按键进入倒计时及番茄钟界面，根据自己的学习安排设置学习时间。

我们希望这一功能能够辅助学生进行限时训练、自习时间管理及日常学习规划。

### 03 — 单词

<p align="center">
  <img src="./assets/readme/word-study.webp" alt="单词学习：入口、回忆与释义" width="100%">
</p>

WQN NOTE 4 的单词系统与 WQN Cloud 的单词系统相连接，提供智能复习、随机复习与遗忘单词复习等学习方式。

**智能复习**

云端根据 FSRS 算法及用户的历史学习记录安排需要复习的单词。用户可以按照自己的学习计划完成到期单词的复习及新词学习。

**随机复习**

用户可以从已有词库中随机选取单词进行复习，适合不以固定复习计划为目的的日常单词练习。

**遗忘的单词**

用户可以针对历史学习中未能正确回忆的单词进行复习。

WQN NOTE 4 支持离线单词学习。在完成必要的数据同步后，用户无需持续连接网络即可开展学习，并在重新联网后将实际学习结果同步至 WQN Cloud。

关于单词学习状态、FSRS 调度及复习安排的具体实现，请参阅云端仓库。

### 04 — 笔记

笔记页是用户在 WQN NOTE 4 上进行错题与笔记复习的主要入口。

用户可以在校外通过 WQN Web、App 或 MCP 整理学习内容，再将相关内容同步至 NOTE 4，在校内进行阅读与复习。

#### 笔记复习

<p align="center">
  <img src="./assets/readme/note-library.webp" alt="笔记本列表" width="420">
</p>

支持阅读 WQN 笔记本中的学习笔记，包括知识总结、解题方法及相关图片。

#### 错题复习

<p align="center">
  <img src="./assets/readme/problem-review.webp" alt="错题列表与复习自我评价" width="100%">
</p>

支持在设备上查看错题的题干、小问、选项、参考答案及解析等学习内容。

用户可以先在纸上独立完成题目，再通过 NOTE 4 查看答案并对本次复习情况进行自我评价。

WQN NOTE 4 不要求学生完全在设备上完成作答。我们希望它能够与现有的纸笔学习方式相结合，承担题目展示、答案查看与学习结果记录等工作。

笔记与错题均支持离线复习。设备将实际产生的学习记录保存，并在重新联网后同步至 WQN Cloud。

### 05 — Todo

<p align="center">
  <img src="./assets/readme/todo.webp" alt="Todo 任务列表" width="420">
</p>

Todo 页用于查看及管理日常学习任务。

用户可以通过 WQN Web、WQN App、WQN MCP，或直接使用 NOTE 4 上的 AI 助手安排 Todo，并在设备上查看任务及确认完成情况。

例如，用户可以在校外根据自己的学习情况制定第二天的复习计划，也可以在校内通过语音助手记录临时产生的学习任务。

不同客户端使用同一套云端 Todo 数据。

### 06 — AI

根据学生在实际学习中的使用情况与反馈，我们为 WQN NOTE 4 设计了三种具有不同定位的 AI 模式：

| 模式 | 定位 | 实现方式 |
|---|---|---|
| Flash | 实时交互 | 实时语音模型 |
| STD | 日常学习辅助 | ASR、Reasoning LLM 与学习工具 |
| Agent | 长程任务 | 远程 OpenCode Harness |

我们并不希望使用同一种 AI 交互方式处理所有学习任务。背诵检测、复杂题目讲解与长程信息查询具有不同的交互需求，因此，我们分别为这些场景设计了相应的 AI 模式。

#### Flash

Flash 定位于实时交互，目前主要针对 StepFun 实时语音模型进行适配。

Flash 通过 WQN Cloud 的实时语音服务实现实时音频通信，使用户能够通过语音与 AI 进行低延迟交互。

Flash 适合用于：

- 背诵检测。
- 单词背诵训练。
- 日常知识问答。
- 简单的学习内容讨论。
- 通过语音创建笔记及安排 Todo。

Flash 同时可以通过 WQN 提供的设备学习工具访问部分学习内容，使实时语音交互能够与 WQN 的学习功能相结合。

#### STD

STD 定位于日常学习辅助，支持接入具有 Reasoning 能力的语言模型。

相较于 Flash，STD 不以实时语音交互为主要目标，而是更加关注模型对复杂学习问题的理解与分析能力。

用户可以通过语音输入问题，在确认语音识别结果后，将问题发送至云端模型，并在 NOTE 4 上查看模型的回答。

STD 适合用于：

- 较为复杂的题目讲解。
- 知识点分析。
- 解题方法讨论。
- 学习内容总结。
- 结合已有错题进行学习辅助。

STD 可以访问 WQN 提供的学习工具，并通过主动提问、输入确认及操作确认等方式与用户进行交互。

<p align="center">
  <img src="./assets/readme/std-confirm.webp" alt="STD 写入操作确认" width="420">
</p>

<p align="center"><sub>STD 操作确认（主机渲染测试画面）</sub></p>

我们希望 AI 在讲解错题时，不只是直接给出答案，而是能够根据学生的实际情况，通过提示与分步骤讲解，帮助学生理解题目并独立完成学习。

#### Agent

<p align="center">
  <img src="./assets/readme/agent.webp" alt="Agent 会话选择" width="420">
</p>

Agent 定位于长程任务，通过 WQN Cloud 接入远程 OpenCode Harness。

与 Flash 和 STD 不同，Agent 不依赖固定的单次模型调用流程，而是由远程 Agent Harness 负责组织模型、工具及任务执行过程。

用户可以在 WQN NOTE 4 上选择远程工作区中的会话，发送 Prompt，并实时查看 Agent 的回答及执行信息。

目前的 Agent 交互包括远程会话管理、历史记录、流式回答、Reasoning 信息、工具调用信息、Agent 主动提问及任务中断等能力。

Agent 适合用于：

- 复杂信息查询。
- 需要多步骤完成的学习任务。
- 学习资料整理。
- 借助外部 MCP 或 Skills 开展的学习工作。
- 需要较长时间进行分析的任务。

Agent 所使用的模型、Provider、MCP、Skills 及其他 Harness 配置，应在远程 OpenCode 环境中完成，WQN NOTE 4 负责提供与远程 Agent 交互的设备界面。

---

## WQN NOTE 4 与 WQN Cloud

WQN NOTE 4 是 WQN 的一种客户端，而不是一个独立于 WQN Cloud 的学习系统。

设备上的错题、笔记、单词、Todo 及学习记录，与 WQN Web、App 和 MCP 使用同一套云端学习数据。

用户可以在校外使用 Web 或 AI 客户端完成较为复杂的内容录入与整理工作，在校内通过 NOTE 4 完成相应的学习与复习。

在 NOTE 4 上产生的学习记录，可以在联网后同步至 WQN Cloud，并用于后续的学习状态更新及复习安排。

### 云端服务

WQN Cloud 为 NOTE 4 提供设备管理、学习数据同步、复习调度及 AI 服务。设备业务接口基于 Next.js 实现，实时语音通信由基于 Bun 的 WebSocket 服务实现。

复杂的学习调度、AI 推理、长期数据管理及图片处理由云端负责。设备端则负责学习内容展示、按键交互、音频处理、本地存储及离线学习。

有关云端架构及数据接口，请参阅 [WQN Cloud](https://github.com/helemazuba-boop/Wrong-Question-Notebook)。

### 离线学习

考虑到学生在校内不一定具备持续、稳定的网络连接，WQN NOTE 4 将离线学习作为重要的设计内容。在完成学习内容同步后，设备能够在离线环境下进行受支持的单词、错题及笔记复习。离线学习过程中产生的记录会保存在设备端，并在网络恢复后同步至云端。

Flash、STD、Agent 等依赖远程 AI 服务的功能仍然需要网络连接。

---

## 硬件与固件

WQN NOTE 4 目前主要基于 Zectrix Note 4 硬件平台开发。

固件使用 ESP-IDF，并针对 ESP32-S3 的资源限制及电子墨水屏的显示特性进行设计。

| 项目 | 当前目标 |
| --- | --- |
| 硬件平台 | Zectrix Note 4 |
| MCU | ESP32-S3 |
| 显示屏 | 4.2 英寸电子墨水屏，400 × 300 |
| Flash | 16 MiB |
| 输入 | 物理按键 |
| 框架 | ESP-IDF 5.5.6（v1.0.0 依赖锁） |

固件的主要工作包括：

- 墨水屏页面显示与按键交互。
- 学习内容及图片资源的本地管理。
- 云端设备认证与数据同步。
- 离线学习会话与学习记录保存。
- 音频采集及播放。
- 实时语音交互。
- 云端 AI 流式响应展示。
- 远程 Agent 会话交互。
- 设备配置与状态管理。

在界面设计中，我们希望尽可能减少不必要的视觉元素与交互步骤，使用户能够快速进入实际的学习任务。

<p align="center">
  <img src="./assets/readme/settings.webp" alt="设备设置" width="420">
</p>

---

## 构建与烧录

本仓库包含 WQN NOTE 4 的固件源码。

预编译刷机包请参阅 [GitHub Releases](https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/releases/latest)。源码构建、烧录与恢复说明请参阅 [固件工程 README](./firmware/wqn-zectrix-note4/README.md) 与 [文档索引](./firmware/wqn-zectrix-note4/DOCUMENTATION.md)。

固件基于 ESP-IDF 开发。构建、烧录、硬件配置及云端服务接入方式，应以对应固件版本的配置文件和构建文档为准。

不同硬件型号及固件版本可能具有不同的 Flash 分区、引脚配置及显示屏驱动，未经适配的设备不应直接使用本仓库的固件进行烧录。

---

## 项目状态

WQN NOTE 4 仍处于活跃开发与实际学习验证阶段。

我们持续根据学生的使用反馈，对学习流程、页面交互、AI 模式及离线学习能力进行调整。

不同固件版本及验证分支所包含的功能可能存在差异，部分功能仍在持续测试与完善中。

我们希望 WQN NOTE 4 最终能够成为一台真正融入学生日常学习的设备，而不是一台仅仅展示 ESP32、墨水屏与 AI 能力的实验性产品。

---

## 相关仓库

| Repository | 说明 |
|---|---|
| [Wrong-Question-Notebook](https://github.com/helemazuba-boop/Wrong-Question-Notebook) | WQN Cloud、Web、App、MCP、Skills 及设备云端服务。 |
| [WQN-Knowledge-Registry](https://github.com/helemazuba-boop/WQN-Knowledge-Registry) | WQN 使用的标准学科知识、解题技能与题型知识体系。 |

## 致谢

感谢 Zectrix Note 4 硬件平台及相关开发者为本项目提供的硬件与开发基础。

感谢在实际学习中参与 WQN NOTE 4 测试的学生，以及为设备设计提出意见和建议的老师。

也感谢 WQN 上游项目及所有为 WQN 生态作出贡献的开发者。

## License

本项目基于 **GNU General Public License v3.0** 发布。详见 [LICENSE](./LICENSE)。
