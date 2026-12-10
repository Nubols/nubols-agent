<div align="center">

# Nubols

### 功能扎实的智能体，轻量的运行时。

一个紧凑的 C++ 智能体运行时，支持持久会话、异步委派、工具和自动化。<br>
可在终端中使用、通过桌面应用操作，或基于 HTTP API 构建应用。无需强制接入控制平面。

[![发布版本](https://img.shields.io/github/v/release/Nubols/nubols-agent?label=release&color=6366f1)](https://github.com/Nubols/nubols-agent/releases/latest)
[![MIT 许可证](https://img.shields.io/badge/license-MIT-6366f1)](../../LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-6366f1)](../architecture/README.md)
[![资源实测](https://img.shields.io/badge/performance-measured-6366f1)](../reliability.md)

[English](../../README.md) · [Español](README.es.md) · [Português (Brasil)](README.pt-BR.md) · **简体中文**

[官网](https://nubols.com) · [快速开始](#get-started) · [桌面版](https://github.com/Nubols/nubols-desktop) · [文档](https://nubols.com/docs) · [性能](#small-by-design-measured-in-practice) · [云端](https://nubols.com/cloud)

</div>

<p align="center">
  <a href="https://github.com/Nubols/nubols-desktop">
    <img src="../assets/nubols-desktop.png" alt="Nubols Desktop：共享工作区界面中的会话侧栏、模型选择器和消息输入区" width="900">
  </a>
</p>

<p align="center"><strong>一个运行时，支持终端、桌面和托管界面。</strong></p>

<a id="small-by-design-measured-in-practice"></a>

## 轻量源于设计，性能经过实测

Nubols 以原生 C++17 实现智能体循环、工具、上下文和会话存储，
并非只是套在另一款编程 CLI 上的图形界面。本地运行时不需要 Nubols 账号、
Node.js、Python、Redis 或数据库服务器。受支持的服务商桥接方式和可选工具
各有其依赖项和访问条款。

| 已记录的 Linux 工作负载 | 运行时内存 / 测试覆盖 |
| --- | --- |
| 终端含工具调用的长时间稳定性测试 | 预热并释放后测得的 RSS 为 **18.7–20.9 MiB** |
| HTTP 含工具调用的长时间稳定性测试 | 预热并释放后测得的 RSS 为 **20.9–27.5 MiB** |
| 合并稳定性验证 | **48 个周期，共 960 轮含工具调用的交互** |

以上是 [2026-10-10 记录的结果](../reliability.md#local-result-2026-10-10)，
并非通用的内存上限，也不是对所有当前发行版的基准测试。RSS 针对运行时进程，
包含共享内存页，不计入辅助进程、模型服务器和 TLS。这些测试使用确定性的本地服务商
验证真实工具、历史记录和用量统计，而非模型的决策质量。

[性能分析套件](../../profiling/docs/benchmarking.md)还覆盖并发会话、钩子、长上下文、
大型响应、慢速读取方和会话频繁创建与销毁。它记录实际的服务商请求重叠情况、
二进制文件身份和回归检查，而不会把请求的并发数当作实际达到的并发数。

## 功能齐全，不必堆叠复杂组件

| 能力 | 已提供的功能 |
| --- | --- |
| **选择模型** | 支持云端 API、兼容端点、本地 Ollama 模型，以及文档说明的 ChatGPT / Claude Code 登录方式。[服务商 →](../models.md) |
| **异步委派，不阻塞主任务** | 子智能体拥有独立上下文，可选择模型、报告进度、取消任务并恢复工作。默认情况下，子智能体共享工作目录，而不是使用隔离的工作树。[子智能体 →](../subagents.md) |
| **使用真正的工具** | 有范围限制的文件读取、精确编辑、搜索、持久交互式终端和后台完成通知。[文件 →](../files.md) · [终端 →](../terminals.md) |
| **按需扩展** | MCP、技能、按作用域生效的规则、智能体配置，以及定时、文件、Webhook 或 Telegram 触发器。事件钩子需要进程持续运行。[扩展能力 →](../skills-commands-rules.md) · [自动化 →](../automation.md) |
| **保持掌控** | 工具权限、受支持的 Linux 写入限制、受跟踪编辑的审阅与撤销，以及用量与预算控制。这些是各自独立的边界，并不构成全面隔离。[权限 →](../permissions.md) · [配置 →](../config.md) |
| **保留工作成果** | 持久化的会话历史和流式回复检查点，以及有文档说明的崩溃与重启行为。恢复不会回滚外部副作用，也不会自动重放被中断的工具调用。[恢复 →](../recovery.md) |

## 同一引擎，多种工作方式

```sh
nubols                                      # 交互式终端
nubols --batch "Inspect this project and run its tests."  # 脚本和作业
nubols --serve                              # 需身份验证的 HTTP / SSE API
```

服务器默认绑定到回环地址；普通终端使用不会开启 HTTP 监听端口。
远程部署前，请先阅读 [API 与身份验证指南](../api.md)。

- **终端与批处理：** 在本地、通过 SSH 或通过脚本工作，并获取结构化结果。
- **[桌面版](https://github.com/Nubols/nubols-desktop)：** 在 Tauri 应用中使用聊天、文件、终端、变更审阅和用量查看功能。
- **[云端](https://nubols.com/cloud)：** 使用相同运行时和共享界面的托管持久化 Linux 工作区。云端是可选服务，本地使用无需依赖它；本地数据与托管数据保持分离。

<a id="get-started"></a>

## 快速开始

**Linux x86_64 · Windows 通过 WSL 2 使用 · macOS 为实验性支持**

在 Linux 或 WSL 2 中的 Ubuntu 上安装：

```sh
curl -fsSL https://nubols.com/install.sh | bash
nubols
```

运行 `/auth` 连接服务商，再运行 `/models` 选择模型。可以试试：

> 检查这个项目，并说明如何运行测试。不要编辑文件。

模型服务可能另行收费。本地 Ollama 推理需要单独的服务器和计算资源。
运行 `nubols doctor` 可诊断安装与配置问题；`nubols update` 会更新由安装程序管理的副本。
如果找不到 `nubols` 命令，请打开一个新终端。

<details>
<summary><strong>Windows 安装</strong></summary>

在 PowerShell 中运行以下命令。它会安装到默认 WSL 发行版中，并在 Windows 中添加
`nubols` 命令；该命令会在 WSL 中以当前文件夹为工作目录运行：

```powershell
irm https://nubols.com/install.ps1 | iex
```

Agent 并非 Windows 原生可执行文件。前置条件和其他平台的说明见[安装指南](../installation.md)。

</details>

<details>
<summary><strong>从源码构建</strong></summary>

在 Ubuntu/Debian 上：

```sh
sudo apt-get install -y build-essential make libcurl4-openssl-dev libssl-dev git ca-certificates
make -j2 nubols
./nubols
```

受支持的 Linux 发行构建会动态链接发行版的库，需要 CA 证书、供 Shell 工具使用的 Bash，
以及供编辑跟踪使用的 Git。它不是完全静态链接的可执行文件。
详见[构建产物兼容性约定](../linux-compatibility.md)。
macOS 支持仍处于实验阶段；不支持原生 Windows。

</details>

### 容器——计划中的分发方式

公开的即用型镜像仍在**规划中，本次变更并未发布镜像**。
方案以 GitHub Container Registry、不可变的版本化发布、非 root 运行和持久化状态为起点。
浏览器和服务商 CLI 仍为可选组件。
范围与发布门槛详见[容器分发计划](../development/container-distribution.md)。
在镜像发布并通过验证之前，不承诺提供任何镜像仓库拉取命令。托管服务仍是独立的产品服务。

## 可供检验的工程实践

- **[故障与长时间稳定性验证](../reliability.md)：** 服务商/MCP 断连、存储故障、取消、并发写入，以及在交互轮次中断后的重启。
- **[性能工具](../../profiling/README.md)：** 可复现的离线工作负载、原生资源测量和回归比较。
- **[Linux 兼容性](../linux-compatibility.md)：** 针对确切构建产物的用户空间/内核、ABI、安装程序、升级和回滚验证。
- **[架构](../architecture/README.md)与[运行时 API](../api.md)：** 集成前先了解各项边界。

这些是有明确范围的工程测试，并不保证覆盖每一种故障模式、平台或真实在线服务商。
各发行版仍需单独验证。

## 探索与贡献

[文档](https://nubols.com/docs) · [智能体配置](../agents.md) · [MCP](../mcp.md) · [批处理](../batch.md) · [贡献指南](../../CONTRIBUTING.md) · [安全](../../SECURITY.md)

本仓库负责运行时、TUI 和 API。
[Nubols UI](https://github.com/Nubols/nubols-frontend) 负责可复用界面；
[Nubols Desktop](https://github.com/Nubols/nubols-desktop) 负责原生集成。
README 的翻译不代表应用支持相应的界面语言；请参阅[翻译维护说明](README.md)。

## 许可证

采用 [MIT 许可证](../../LICENSE)。所包含的依赖项保留各自的许可证；
请参阅[第三方声明](../../THIRD_PARTY_NOTICES.md)。
模型服务、可选工具和托管服务适用各自独立的条款。
