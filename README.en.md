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
  <strong>An open-source e-paper learning device designed for school.</strong>
</p>

<p align="center">
  <a href="https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/releases/latest">Download firmware</a> · <a href="https://github.com/helemazuba-boop/Wrong-Question-Notebook">WQN Cloud</a> · <a href="https://wqn.helema.cn">WQN Web</a> · <a href="https://github.com/helemazuba-boop/WQN-Knowledge-Registry">Knowledge Registry</a>
</p>

<p align="center">
  <a href="./README.md">简体中文</a> · English
</p>

---

## About WQN NOTE 4

WQN NOTE 4 is WQN's response to the widespread restrictions on students carrying electronic devices in Chinese schools.

In our own studies, we found that although many digital tools can help students, restrictions on where they can be used make it difficult to integrate them into everyday study at school.

We collected feedback from teachers and school administrators on the use of electronic devices for learning and used it to inform the design of WQN NOTE 4.

We hope to bring parts of WQN's learning capabilities into schools through a dedicated device, while minimizing disruption to normal study.

WQN NOTE 4 is currently developed for Zectrix Note 4, using an ESP32-S3 and e-paper display, with WQN Cloud providing learning data synchronization, review scheduling, and AI services.

It is not a general-purpose smart device, nor does it attempt to reproduce the full WQN Web application within limited hardware resources.

**WQN NOTE 4 has no entertainment features, and never will.**

For WQN's design philosophy, wrong-question system, learning scheduling, and cloud features, see the [WQN Cloud repository](https://github.com/helemazuba-boop/Wrong-Question-Notebook).

---

## Features

> The device renders below combine the device master with test framebuffers exported by the native firmware renderer. They show example data, not photographs of a physical unit.

### 01 — Home

<p align="center">
  <img src="./assets/readme/home.webp" alt="Home" width="420">
</p>

The home page shows the current time, date, AI status, and learning tasks.

Users can quickly understand their study arrangements and device status, then navigate to other learning functions using physical buttons.

### 02 — Time

WQN NOTE 4 provides a dedicated time management page.

Users can access the countdown and Pomodoro interfaces with the up and down buttons, and set study time according to their own plans.

We hope this helps with timed exercises, self-study time management, and everyday study planning.

### 03 — Word Study

<p align="center">
  <img src="./assets/readme/word-study.webp" alt="Word study: entry, recall and meaning" width="100%">
</p>

The vocabulary system on WQN NOTE 4 connects to WQN Cloud and provides smart review, random review, and review of forgotten words.

**Smart review**

The cloud schedules vocabulary review using FSRS and the user's learning history. Students can review due words and learn new words according to their own study plans.

**Random review**

Users can randomly select words from existing vocabulary decks, suitable for practice outside a fixed review schedule.

**Forgotten words**

Users can revisit words they could not correctly recall during earlier study.

WQN NOTE 4 supports offline vocabulary learning. Once the required data is synchronized, students can study without a continuous network connection and synchronize actual learning results after reconnecting.

For details on learning state, FSRS scheduling, and review arrangements, see the cloud repository.

### 04 — Notes

The Notes page is the main entry point for reviewing problems and notes on WQN NOTE 4.

Users can organize learning content outside school through WQN Web, App, or MCP, then synchronize it to NOTE 4 for reading and review at school.

#### Note review

<p align="center">
  <img src="./assets/readme/note-library.webp" alt="Notebook list" width="420">
</p>

Read notes from WQN notebooks, including knowledge summaries, problem-solving methods, and related images.

#### Problem review

<p align="center">
  <img src="./assets/readme/problem-review.webp" alt="Problem list and review self-assessment" width="100%">
</p>

Users can view problem stems, parts, choices, reference answers, and explanations on the device.

Students can first solve the problem independently on paper, then view the answer on NOTE 4 and assess their own review performance.

WQN NOTE 4 does not require students to complete their entire answer on the device. We want it to complement existing pen-and-paper study by presenting problems, revealing answers, and recording learning results.

Both note and problem review support offline study. Actual learning records are stored on the device and synchronized to WQN Cloud after reconnecting.

### 05 — Todo

<p align="center">
  <img src="./assets/readme/todo.webp" alt="Todo task list" width="420">
</p>

The Todo page is used to view and manage everyday study tasks.

Users can arrange tasks through WQN Web, App, MCP, or the AI assistant on NOTE 4, then view tasks and confirm completion on the device.

For example, users can plan the next day's review outside school according to their learning needs, or record new tasks at school with the voice assistant.

All clients use the same cloud Todo data.

### 06 — AI

Based on students' actual study experience and feedback, we designed three AI modes for WQN NOTE 4, each with a different focus:

| Mode | Focus | Implementation |
| --- | --- | --- |
| Flash | Real-time interaction | Real-time voice models |
| STD | Everyday learning assistance | ASR, reasoning LLMs, and learning tools |
| Agent | Longer tasks | Remote OpenCode Harness |

We do not aim to address every learning task with the same AI interaction mode. Recitation checks, complex problem explanations, and longer information searches have different interaction requirements, so we designed corresponding modes.

#### Flash

Flash is designed for real-time interaction and is currently adapted primarily to StepFun real-time voice models.

Flash uses WQN Cloud's real-time voice service to provide low-latency voice interaction with AI.

Flash is suitable for:

- Checking recitation.
- Vocabulary recitation practice.
- Everyday knowledge questions.
- Simple discussions of learning content.
- Creating notes and arranging Todo tasks by voice.

Flash can also access supported learning content through WQN's device learning tools, integrating real-time voice interaction with WQN learning features.

#### STD

STD is designed for everyday learning assistance and supports language models with reasoning capabilities.

Unlike Flash, STD does not prioritize real-time voice interaction. It focuses more on understanding and analyzing complex learning problems.

Users can ask questions by voice, confirm the transcription, send the question to a cloud model, and view its response on NOTE 4.

STD is suitable for:

- Explaining more complex problems.
- Analyzing knowledge points.
- Discussing problem-solving methods.
- Summarizing learning content.
- Providing learning assistance using existing wrong questions.

STD can access WQN learning tools and interact with users through questions, input confirmation, and operation confirmation.

<p align="center">
  <img src="./assets/readme/std-confirm.webp" alt="STD write confirmation" width="420">
</p>
<p align="center"><sub>STD write-operation confirmation (host-renderer test frame)</sub></p>

We want AI to do more than give answers directly when explaining wrong questions. Through hints and step-by-step explanations suited to actual student needs, it can help students understand problems and learn independently.

#### Agent

<p align="center">
  <img src="./assets/readme/agent.webp" alt="Agent session picker" width="420">
</p>

Agent is designed for longer tasks and connects to a remote OpenCode Harness through WQN Cloud.

Unlike Flash and STD, Agent does not rely on a fixed single-model-call process. The remote Agent Harness organizes models, tools, and task execution.

Users can select sessions in remote workspaces on NOTE 4, send prompts, and view Agent responses and execution information as they arrive.

Current Agent interactions include remote session management, history, streaming responses, reasoning information, tool-call information, AI-initiated questions, and task interruption.

Agent is suitable for:

- Complex information searches.
- Learning tasks that require multiple steps.
- Organizing learning materials.
- Learning activities using external MCP tools or Skills.
- Tasks requiring longer analysis.

Models, providers, MCP, Skills, and other Harness settings should be configured in the remote OpenCode environment.

WQN NOTE 4 provides an interface for interacting with a remote Agent, rather than running the complete Agent Harness on ESP32.

---

## WQN NOTE 4 and WQN Cloud

WQN NOTE 4 is one WQN client, not a separate learning system independent of WQN Cloud.

The device shares cloud data for problems, notes, vocabulary, Todo, and learning records with WQN Web, App, and MCP.

Users can perform more complex content entry and organization outside school through the Web or AI clients, then use NOTE 4 for study and review at school.

Learning records generated on NOTE 4 can be synchronized to WQN Cloud when connected and used to update learning state and arrange subsequent review.

### Cloud services

WQN Cloud provides device management, learning data synchronization, review scheduling, and AI services for NOTE 4. Device business APIs are implemented with Next.js; real-time voice communication uses a WebSocket service built with Bun.

Complex learning scheduling, AI inference, long-term data management, and image processing are handled in the cloud. The device handles learning content presentation, button interactions, audio processing, local storage, and offline study.

See [WQN Cloud](https://github.com/helemazuba-boop/Wrong-Question-Notebook) for cloud architecture and data interfaces.

### Offline study

Because students may not have a continuous, stable network connection at school, offline study is an important part of the design of WQN NOTE 4.

Once learning content is synchronized, devices can carry out supported word, problem, and note review offline.

Records generated during offline study are stored on the device and synchronized when connectivity is restored.

Offline study does not mean all features operate independently of the cloud. Flash, STD, Agent, and other functions that rely on remote AI services still require a network connection.

---

## Hardware and firmware

WQN NOTE 4 is currently developed primarily for the Zectrix Note 4 hardware platform.

The firmware uses ESP-IDF and is designed around the resource limits of ESP32-S3 and the characteristics of e-paper displays.

| Item | Current target |
| --- | --- |
| Hardware platform | Zectrix Note 4 |
| MCU | ESP32-S3 |
| Display | 4.2-inch e-paper, 400 × 300 |
| Flash | 16 MiB |
| Input | Physical buttons |
| Framework | ESP-IDF 5.5.6 (v1.0.0 dependency lock) |

Firmware responsibilities include:

- E-paper page rendering and button interactions.
- Local management of learning content and images.
- Cloud device authentication and synchronization.
- Offline study sessions and learning record storage.
- Audio capture and playback.
- Real-time voice interaction.
- Presentation of streaming cloud AI responses.
- Remote Agent session interaction.
- Device configuration and status management.

In designing the interface, we aim to minimize unnecessary visual elements and interaction steps so users can quickly get to the actual learning task.

<p align="center">
  <img src="./assets/readme/settings.webp" alt="Device settings" width="420">
</p>

---

## Building and flashing

This repository contains the source code of WQN NOTE 4 firmware.

For prebuilt flashing packages, see [GitHub Releases](https://github.com/helemazuba-boop/wqn-zectrix-note4-firmware/releases/latest). For building, flashing, and recovery, see the [firmware project README](./firmware/wqn-zectrix-note4/README.md) and [documentation index](./firmware/wqn-zectrix-note4/DOCUMENTATION.md).

The firmware is developed with ESP-IDF. Building, flashing, hardware configuration, and cloud service integration should follow the configuration and build documentation of the corresponding firmware version.

Different hardware models and firmware versions can have different Flash partitions, pin configurations, and display drivers. Do not flash unsupported devices directly with firmware from this repository.

---

## Project status

WQN NOTE 4 remains under active development and is being tested through actual study.

We continue to adjust learning workflows, page interactions, AI modes, and offline learning based on student feedback.

Capabilities may differ between firmware releases and validation branches. Some features are still being tested and refined.

We hope WQN NOTE 4 ultimately becomes a device that genuinely fits into students' daily studies, rather than an experimental product that merely demonstrates ESP32, e-paper, and AI capabilities.

---

## Related repositories

| Repository | Description |
| --- | --- |
| [Wrong-Question-Notebook](https://github.com/helemazuba-boop/Wrong-Question-Notebook) | WQN Cloud, Web, App, MCP, Skills, and device cloud services. |
| [WQN-Knowledge-Registry](https://github.com/helemazuba-boop/WQN-Knowledge-Registry) | Standard subject knowledge, problem-solving skills, and problem types used by WQN. |

## Acknowledgements

Thanks to the Zectrix Note 4 hardware platform and its developers for providing the hardware and development foundation of this project.

Thanks to the students who participated in testing WQN NOTE 4 in actual study, and the teachers who offered feedback and suggestions on the device's design.

Thanks also to WQN's upstream project and all developers contributing to the WQN ecosystem.

## License

This project is released under the **GNU General Public License v3.0**. See [LICENSE](./LICENSE).
