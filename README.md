# SPF (Silver Palace Framework)

**银宫框架（Silver Palace Framework）** 是一款面向 **Unreal Engine 5.4（《白银之城》）** 的原生 C++17 ASI 运行时框架，致力于将 **UE 原生资源打包** 与 **声明式逻辑/控制/UI** 彻底解耦。

> 设计理念借鉴 [EFF](https://github.com/ssice-a/EFF)，但完全基于 UE 5.4 原生反射、原生物理与 Pak/IoStore 管线实现，无任何内嵌美术资源与 DX12 游戏渲染钩子。

---

## 核心特性

- **资产与逻辑彻底分离**：网格、贴图、材质、Niagara 粒子、动画（`AnimSequence` / `AnimMontage`）和后处理物理蓝图（`PPABP`）全部走 UE 原生 Pak/IoStore；显隐切换、热键、滑块参数、动作触发、消融过渡、3D 骨骼交互、弹簧滤波与材质/MPC 覆写统一由编译型声明文件 `mod.ini` 与 `SPF.asi` 驱动。
- **零 DX12 钩子独立分层控制台**：内置离屏 D3D11 分层窗口（`SpfModHubPanel`，支持中/英双语与磨砂玻璃主题），不挂钩游戏 DX12 SwapChain；采用不可变快照、滑块乐观更新 + 事件序号防回弹机制，渲染线程与游戏主线程零锁竞争。
- **实时材质编辑器与消融/半透**：支持在线枚举角色材质槽、实时开关槽位显隐、克隆官方半透母材质平滑调透明度（`100%` 自动无损还原原材质）、动态调节标量/向量参数、捕获组合预设并一键保存为自定义 `mod.ini`，支持第三方纯 Pak 角色包无冲突导入。
- **零场景扫描与低开销设计**：通过 `USkinnedMeshComponent` 生命周期 VTable 钩子与原生 C++ Detour 精确追踪目标网格，提供 3 模式无锁白名单、零扫描 `FName` 缓存、后台线程编译热重载与静默期 `0 Hz` 休眠，避免游玩与拖动滑块时的主线程卡顿。
- **零资源内嵌 DLL**：`SPF.asi` 仅含纯代码（`/MT /W4 /WX` 静态链接），29 套 ModHub 线条图标采用外部预烘焙 `.dds`（`assets/icons/builtin/`）按需懒加载与 LRU 回收。
- **完整作者扩展能力**：支持原生 `KawaiiPhysics` / `AnimDynamics` / `UnifiedPPABP` 后处理蓝图链、3D 骨骼点击拖拽交互（`[Interact*]` + `[Spring*]`）、全局 `[MPC*]` 光影覆写，以及可选的作者自定义 UE UMG 浮窗桥接（`BFL_SpfApi`）。

---

## 默认快捷键

| 快捷键 | 功能 |
| :--- | :--- |
| `Insert` | 打开 / 关闭 SPF 独立控制台（可在 `spf.ini` 或设置页修改） |
| `Ctrl + Insert` | 强制呼出 ASI 独立分层控制台 |
| `F10` | 热重载 `spf.ini` 与全部 `mod.ini`（默认不吞键，可与极光热重载联动） |
| `F11` | 全局暂停 / 恢复全部 Mod 覆写与外观效果 |

---

## 目录结构

```text
SPF/
├── assets/icons/builtin/   # 29 套外部预烘焙 DDS 图标（绝不编进 DLL）
├── config/                 # 默认全局配置（spf.ini / ue54_offsets.ini / game_profile.ini）
├── deps/imgui/             # Dear ImGui（Win32 + D3D11/DX12 + Null）
├── docs/                   # 架构规范、mod.ini v1 语法、资源调度与自定义 UMG 指南
├── examples/               # 角色换装、3D 交互、全局消融、全局材质/MPC 与自定义 UI 示例
├── src/
│   ├── core/               # 纯 C++17 核心：INI 解析、表达式字节码 VM、状态存储、输入路由
│   ├── assets/             # 外部资源懒加载（DDS/WIC LRU）与 IoStore (.utoc) 扫描器
│   ├── ui/                 # 磨砂玻璃控制台面板与 UMG 浮窗编排器
│   ├── ue/                 # UE 5.4 反射桥接、材质/物理/动画适配、VTable 钩子与 x64 Detour
│   └── entry/              # ASI 入口、独立离屏 D3D11 分层窗与 Win32 输入挂钩
├── tests/                  # 核心单测、20k-INI 性能与泄漏压测、UI 冒烟测试与宿主集成测试
└── tools/                  # CLI 校验/转换工具、DX12 预览器、部署脚本与 UE 5.4 作者蓝图模板
```

---

## 构建、验证与部署

### 环境要求
- Windows 10/11 x64
- Visual Studio 2022（MSVC x64 工具链，C++17）

### 一键编译与全套测试

```bat
build.bat
```

脚本将依次完成：
1. 编译 `bin/SPF.asi`（`/MT /W4 /WX /std:c++17`，零警告、零 DX12 导入）；
2. 构建工具链：`bin/spf_validate.exe`（`mod.ini` 校验器）、`bin/spf_convert.exe`、`bin/spf_ui_preview.exe`；
3. 自动运行全部 4 套验证套件（`test_spf_core`、`test_spf_perf`、`test_spf_ui_smoke`、`test_spf_dx12_hook`）及全部示例配置校验。

### 本地部署至极光（Aurora）

```powershell
powershell -ExecutionPolicy Bypass -File tools\deploy_aurora.ps1
```

---

## 相关文档

- [架构设计与 `mod.ini` v1 规范](docs/architecture-and-spec.md)
- [资源与调度实用指南](docs/resource-scheduling-guide.md)
- [面板性能与零锁渲染说明](docs/panel-performance.md)
- [作者自定义 UMG 与壳层接入指南](docs/umg-author-guide.md)
- [作者自定义 UI SDK](docs/Author_Custom_UI_SDK.md)
- [UE 5.4 角色蓝图模板工程说明](tools/ue_author/README.md)
