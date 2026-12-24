# SPF 领域模型与固定约束

## 权威文档
- [架构与 mod.ini v1 规范](docs/architecture-and-spec.md)
- [作者自定义 UMG 与壳层接入指南](docs/umg-author-guide.md)

## 配套制作工具仓库（独立分仓 · 早期开发中）
- Blender 插件：[ssice-a/SPF-blender](https://github.com/ssice-a/SPF-blender)（本地：`E:\vscode\SPF-blender`）
- UE 5.4 编辑器插件：[ssice-a/SPF-ue](https://github.com/ssice-a/SPF-ue)（本地：`E:\vscode\SPF-ue`）

## 固定约束
1. **零资源内嵌 DLL**：严禁将 PNG、图标图集、字体或着色器贴图二进制数组编译进 `SPF.asi`。所有 UI 图标沿用 UE 逻辑资源路径（`/Game/ModHub/Core/IC_Mod_*`），按需从外部 `assets/icons/builtin/`（`.dds` 优先、`.png` 兜底）或 `<ModDir>/icons/` 加载，并受 64 MB LRU 与 F10 代际回收约束。
2. **100% UE 原生资产与原生物理，绝不重复造轮子**：
   - 网格、贴图、静态材质、Niagara 粒子、UMG 浮窗（`WBP_*`）、K 帧动画（`UAnimSequence` / `UAnimMontage`）、复杂服装物理与约束（`UnifiedPPABP` / `ABP_Phys_*` / `Control Rig`）全部走 UE 原生 Pak（不做自定义 `.effanim` 格式，不复刻 Unity Bundle 改写）；
   - 默认不配置全角色物理。支持基于 `UnifiedPPABP` 3 槽（`SpfActionLayer` / `SpfPrePhysicsAddon` / `SpfPostPhysicsAddon`）的 UE 5.4 原生 `LinkAnimGraphByTag` 可组合后处理蓝图挂载，以及 `[PhysicsRule*]` 节点级独占优先级仲裁与 F10/F11 完整还原。
3. **单一编译型 `mod.ini` 与组件级多 Mod 合成器**：所有参数、按键、动作、规则、`[Transition*]` 消融过渡（无跳变中途反转）、`[Physics*]` / `[PhysicsProfile*]`、`[Interact*]` 3D 鼠标交互（含相机深度裁决）、`[Spring*]` 1D 信号滤波、`[MPC*]` 优先级仲裁与 `[UIWidget*]` 声明均在加载与后台热重载线程预编译并事务提交；支持 `instance_scope=shared|per_role|per_instance`、`priority=`、`requires=`、`conflicts=`、`min_spf_version=` 以及 `target.is_player` / `target.role` / `target.actor_name` / `target.mesh` 上下文表达式。
4. **零场景扫描与非塌陷 3 模式白名单**：通过 `USkinnedMeshComponent` 资源绑定与注册生命周期按逻辑路径命中登记；3 模式无锁白名单（关 / 严格 Mod 目标 / 全局规则零分配快速预筛）避免开启全局规则后性能塌陷；无启用 Mod 消费 `mouse.*`/`[Interact*]` 时鼠标射线与窗口钩子完全跳过（`0 ns` 开销）。
5. **独立 ASI 主控面板权威 + UMG 收口为可选浮窗/桥接**：
   - 独立离屏 D3D11 分层窗口（`SpfModHubPanel`，1:1 复刻 `WBP_ModHub` 视觉，零 DX12 游戏挂钩、不可变快照零锁渲染）作为 100% 权威主控制台，并内置快捷键冲突高亮、加载错误/警告、SEH 熔断告警与一键导出 `_SPF/diagnostics_dump.txt` 诊断快照；
   - `SpfUiOrchestrator` 聚焦可选作者自定义 UE UMG 浮窗（`mode=overlay` + Way A `bind.*` / Way B `BFL_SpfApi`），并在显式配置 `ui_frontend=umg_shell` 时保留 `mode=shell` / `tab_content` 兼容。
6. **严守线程边界与底线安全**：所有 UE `UObject`/VTable 变更严格在 GameThread 提交；6 字段零序号 ABA 防护 `ResolveWeak` + `RootSet` 引用计数钉住 + 原子文件替换 + SEH 熔断器 + 4 MB 日志轮转 + `ReadDirectoryChangesW` 无限目录监控 + 后台线程编译 F10 热重载。
7. **数据驱动抗版本更新与零离线角色表**：禁止在源码或默认配置中硬编码会随游戏更新变动的离线角色字典、游戏专属 MPC/CVar/System 字段或母材质路径；所有游戏语义配置统一外置至带 `profile_version` 的 `config/game_profile.ini` + 持久叠加的 `game_profile.user.ini`（自动热重载）；启动期自动校准 `UStruct` / `FField` / `USkeletalMeshComponent` ABI 偏移，并在 `_SPF/diagnostics_dump.txt` 输出实时偏移与 `SPGameSystem` 清单供免重编排障。
8. **静态 CRT 与多 TU 构建**：生产 `SPF.asi` 使用 `/MT /W4 /WX /std:c++17`，零警告零内嵌资源。

## 固定目录规范与生产 DLL 路径约定
所有新增文件与产物必须严格落入以下固定目录，严禁在根目录或 `bin/` 混放杂项：

| 目录 / 路径 | 用途与固定归属 | Git 跟踪 |
| :--- | :--- | :---: |
| **`bin/SPF.asi`** | **唯一权威生产插件 DLL/ASI 产出路径**（纯代码、零内嵌资源、零 DX12/DXGI 导入，全静态 CRT） | 否 |
| `bin/tools/` | 本地开发者工具成品（`spf_validate.exe`、`spf_convert.exe`、`spf_ui_preview.exe`） | 否 |
| `build/obj/` | 编译中间目标文件（`.obj`）与编译期 `.pdb` | 否 |
| `build/imgui/` | 缓存的静态库 `spf_imgui.lib` 及其 `.obj` | 否 |
| `build/symbols/` | 调试符号与链接副产物（**`SPF.pdb`**、`SPF.lib`、`SPF.exp` 等；仅供本地崩溃符号化，严禁打入发布包） | 否 |
| `build/tests/` | 自动化测试程序（`test_spf_*.exe`）与测试临时文件 | 否 |
| `dist/` | 发布交付目录（由 `tools/deploy_aurora.ps1` 从 `bin/SPF.asi` 生成：`SPF.asi`、`SPF_Aurora_Plugin.zip`、`SPF_Data_Pack.zip`） | 否 |
| `src/core/` | 跨引擎纯 C++ 内核（INI 解析、表达式 VM、编译器、状态仓库、弹簧/交互、过渡、输入路由、日志） | 是 |
| `src/ue/` | UE 5.4 ABI/反射/材质/物理/发现/VTable 与 UFunction 钩子/x64 Detour/运行时适配 | 是 |
| `src/ui/` | 独立 ImGui 面板、主题与 UMG 编排器 | 是 |
| `src/assets/` | 外部 DDS/PNG 图标加载与 LRU 资源管理、IoStore `.utoc` 扫描器 | 是 |
| `src/entry/` | DLL 入口、运行时宿主、D3D11 分层窗口、Win32 输入子类化、离线 DX12 预览器 | 是 |
| `config/` | 默认外置配置模板权威源（`spf.ini`、`game_profile.ini`、`ue54_offsets.ini`） | 是 |
| `assets/icons/builtin/` | 29 个外部预烘焙 `.dds` 内置分类图标（严禁编译进 DLL） | 是 |
| `examples/` | 官方 `mod.ini` 参考模板与默认逻辑包（如 `SPF_Global_MaterialOverride`、`Rosy_Interact` 等） | 是 |
| `tests/` | 自动化单元、性能回归、UI 冒烟与宿主/覆层集成测试源码 | 是 |
| `tools/cli/` | 命令行与离线预览工具 C++ 源码（`spf_validate.cpp`、`spf_convert.cpp`、`spf_ui_preview.cpp`） | 是 |
| `tools/scripts/` | 构建与资源/UE 辅助脚本（`build_imgui.bat`、`extract_modhub_icons.py`、`ue_generate_spf_api_bp.py`、`ue_prepare_shell_modhub.py`） | 是 |
| `tools/deploy_aurora.ps1` | 一键打包 `dist/` 并同步本地极光缓存与游戏 `_SPF/` 数据目录 | 是 |
| `tools/ue_author/` | UE 5.4 作者蓝图模板工程（含示例 `.uasset` 与 `Verify.ps1`） | 是 |
| `deps/` | 第三方静态源码依赖（`deps/imgui/`） | 是 |
| `docs/` | 架构设计、协议规范、作者指南与性能验证文档 | 是 |
| 仓库根目录 | 仅保留 `build.bat`、`CONTEXT.md`、`README.md`、`.gitignore`、`LICENSE` | 是 |
