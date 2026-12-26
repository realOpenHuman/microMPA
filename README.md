# microMPA

**轻量级 C++20 个人助手，使用 Codex 智能路由，支持微信私聊与可选的 Linux Shell。**

在微信里发一句「明早九点提醒我检查备份」，或把编译日志发给助手排查错误。microMPA 根据任务自动选择模型，不需要手动切换。只想在终端使用？登录 Codex 就可以开始，不必绑定微信。

- **轻量部署**：一个原生 `mpa` 进程，SQLite 保存会话、记忆和提醒。无需 Python、Node.js 或独立数据库服务。
- **智能路由**：日常对话走 Luna，复杂分析交给 Astra。启用 Shell 后，只有 Astra 可以调用命令工具。
- **微信私聊**：通过微信 iLink 扫码绑定，仅处理绑定账号的私聊，支持文字、图片和文件。
- **Linux Shell**：可在编译时启用，通过终端或微信请求执行命令，获取退出码和输出摘要。

## 智能路由怎么工作？

| 你的消息 | 预期路由 | 示例任务 |
| --- | --- | --- |
| 「把刚才的讨论整理成三条」 | Luna · `gpt-6-luna` | 对话、摘要、提醒、内置状态查询 |
| 「对比这两份日志，找出构建失败的原因」 | Astra · `gpt-6.3-astra` | 工程调试、图片理解、复杂文件分析 |
| 「在终端运行 `df -h`，看看哪个分区快满了」 | Astra · Shell 已启用时 | Linux 命令执行与结果分析 |

通常先由 Luna 根据当前消息、图片数量和最近两轮对话的截取片段分类，再由选中的模型回答。分类失败或标签无效时回退到 Luna。启用 Shell 后，命中明确命令关键词的请求会直接交给 Astra；如果 Luna 在处理中才发现需要执行命令，也可以把本轮转交给 Astra。

路由在云端完成，一条消息可能产生多次模型调用。用 `mpa usage` 查看每日调用和 Token 统计。**对话仅支持 Codex**，模型可用性取决于账号权限与服务端支持。可选的 DeepSeek 搜索工具不参与对话推理或模型路由。

## 快速开始

在 Ubuntu 24.04 或 Debian 12 上安装构建依赖：

```bash
sudo apt update
sudo apt install build-essential cmake ninja-build libssl-dev libcurl4-openssl-dev libsqlite3-dev zlib1g-dev libexpat1-dev
```

```bash
git clone https://github.com/realOpenHuman/microMPA.git
cd microMPA
cmake --preset local
cmake --build --preset local
ctest --preset local
```

内存较小的机器可用 `cmake --build build -j1` 降低编译并发。Windows 可在 MSYS2 UCRT64 中安装对应的 GCC、CMake、Ninja 和依赖库，使用相同预设构建 `build/mpa.exe`，不支持 Linux Shell。

### 1. 登录 Codex，在终端试聊

```bash
./build/mpa login-codex
./build/mpa doctor
./build/mpa chat "帮我列出发布一个开源项目之前的检查清单"
```

根据终端提示在浏览器完成授权。`doctor` 只检查本地状态，不验证远端模型权限。不要分享授权链接或回调地址。

### 2. 接入微信（可选）

```bash
./build/mpa login-weixin
./build/mpa run
```

用自己的微信扫描终端二维码，确认后向绑定的助手发一条私聊消息。保持 `run` 进程运行以接收消息、投递提醒和整理记忆。提醒时间按 UTC+8 计算。微信接入取决于账号和 iLink 服务的可用性。

### 3. 启用 Linux Shell（可选）

默认构建不提供 Shell。要启用它，在 Linux 上单独构建：

```bash
cmake -S . -B build-shell -G Ninja -DCMAKE_BUILD_TYPE=Release -DMPA_ENABLE_SHELL=ON
cmake --build build-shell -j2
ctest --test-dir build-shell --output-on-failure
./build-shell/mpa doctor  # 确认 linux_shell 为 true
./build-shell/mpa chat "在终端执行 uname -s，告诉我系统类型"
```

使用微信时先停止原进程，再用 `./build-shell/mpa run` 启动。不要让两个实例共用同一个数据目录运行。

> **安全边界：** 模型可以直接通过 `/bin/sh` 执行命令，不会逐条请求人工确认。程序拒绝以 root 身份执行 Shell，但非 root 并不等于沙箱。请使用独立的低权限账号和隔离环境，不要挂载 SSH 密钥、生产凭据或 Docker 套接字。命令可访问该账号有权读取的文件，输出可能被发送给模型。无需命令执行时请使用默认构建。

## 数据与隐私

默认目录为 `~/.microMPA`。用 `./build/mpa --data /path/to/private-dir doctor` 指定其他目录，登录、聊天和启动服务时需使用同一路径。目录中可能包含登录凭据、聊天记录、媒体和备份，请限制访问权限，不要提交到 Git。

本机保存数据不等于离线推理。分类与回答需要向 Codex 发送相关上下文；微信消息经过微信服务。请勿发送无权共享的内容。

## 许可

项目代码采用 [MIT License](LICENSE)。`vendor/` 中的 nlohmann/json、QR Code generator 和 MiniZip 保留各自的版权声明与许可。microMPA 是独立项目，不代表 OpenAI 或微信官方。
