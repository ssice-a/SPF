# SPF 领域模型与固定约束

## 权威文档
- [架构与 mod.ini v1 规范](docs/architecture-and-spec.md)
- [作者自定义 UMG 与壳层接入指南](docs/umg-author-guide.md)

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
7. **静态 CRT 与多 TU 构建**：生产 `SPF.asi` 使用 `/MT /W4 /WX /std:c++17`，零警告零内嵌资源。
