# SPF（Silver Palace Framework）架构设计 & `mod.ini` v1 规范

> 当前实现详见[资源与调度实用指南](resource-scheduling-guide.md)。本文同时记录设计目标和协议，路线图中的场景覆盖与性能目标需要实机验证。
>
> SPF 面向 UE 5.4。作者在 UE 中制作渲染、动画、骨骼、物理与 UMG 资产，SPF 负责声明编译、输入、实例关联和游戏线程调度。默认使用独立 ASI 面板，可选作者 UMG 外壳。另见[自定义 UMG 指南](umg-author-guide.md)。

---

## 1. 整体分层架构

```mermaid
flowchart TD
    subgraph L1["Layer 1: Mod 资产与声明层 (AuroraMods/ModDir)"]
        PAK["纯 UE 资产 Pak (SK / MI / Texture / UAnimSequence / 纯物理 ABP_Phys / 自定义 UMG WBP_*)"]
        INI["mod.ini (单一权威声明与控制程序, 含 [UIWidget*], 1-3 KB)"]
        EXT["可选旁挂资产 (icons/*.png 子图标, 不内嵌 DLL)"]
        LEGACY["第三方蓝图切换事件（被动观察）"]
    end

    subgraph L2["Layer 2: 跨引擎通用内核 (复用 EFF 纯 C++ 核心)"]
        COMP["INI 编译器 & 字节码执行器 (Parameter / Key / Action / Rule / Transition / PhysicsProfile / Interact / Spring / UIWidget)"]
        STATE["状态中心 (设定值/生效值分离 + sync 通道 + state.json + F10 控制代际)"]
        MATH_CORE["Transition 溶解驱动 + 3D 射线交互与 1D L-stable 信号弹簧滤波核 (非布料求解器)"]
    end

    subgraph L3["Layer 3: UE 5.4 原生轻适配层 (SPF.asi)"]
        REG["Entity Registry (组件生命周期通知与分批补查)"]
        APP["SkinnedMeshCompositor (3层仲裁: ToggleGroup / 全局规则 / Transition 溶解 + 防闪回)"]
        ATTACH["Attachment Manager (独立 SK / Niagara VFX 自动 Attach / CopyPoseFromMesh)"]
        CHAIN["动画蓝图接入与原生物理节点控制"]
        INPUT["Input Router (底层原始物理键 + 焦点/输入框避让 + 全局键/浮窗键仲裁)"]
    end

    subgraph L4["Layer 4: UI 调度层 (独立 ImGui 面板与可选 UMG 外壳)"]
        UMG["SpfUiOrchestrator + IUeUmgBackend (跨关 AddViewportWidgetContent: Shell 换肤 / tab_content / overlay / world_space + bind.* & BFL_SpfApi)"]
        UI["独立 ImGui 面板 (D3D11 离屏合成，按事件刷新)"]
    end

    PAK --> REG
    PAK --> UMG
    INI --> COMP
    EXT --> UI
    LEGACY --> COMP

    COMP --> STATE
    INPUT --> STATE
    INPUT --> UMG
    INPUT --> UI
    UMG <--> STATE
    UI <--> STATE
    STATE --> APP
    STATE --> ATTACH
    STATE --> CHAIN
    MATH_CORE --> APP
    MATH_CORE --> CHAIN

    REG --> APP
    REG --> ATTACH
    REG --> CHAIN
```

### 与 EFF 的复用与取舍边界

| 维度 | 从 EFF 直接复用 / 借鉴 | 针对 UE 5.4（SPF）专门简化或重构 |
| :--- | :--- | :--- |
| **控制语言与执行器** | `eiem_control_program.h`、`eiem_expression.h`、`eiem_author_controls_ini.h`（编译型字节码、事务提交、65,536 指令上限、无 Lua 依赖） | 适配 UE 目标原语（`section`、`morph`、`material`、`attachment`、`physics`、`anim`） |
| **资源加载层** | `ADR-0001` 逻辑路径权威、按需准备、绝不扫描场景猜绑定 | **彻底砍掉 Bundle/PFB/CAB/DDS 改写层**——网格/贴图/材质由极光加载器 + UE 原生 Pak 承载 |
| **热重载与代际** | F10 控制代际热重载、无异常文件指纹校验、编译失败回滚上一代、`reload=preserve\|reset` | 侧重 `mod.ini` / `icons/*.png` 秒级热重载；Pak 资产（含 UE 原生动画与物理蓝图）仍遵循 UE 挂载生命周期 |
| **全局功能 Mod** | `type=logic` + `scope=global`（全局换装消融、全局材质规则、全局物理、3D 交互与弹簧） | 与 ModHub 角色标签页并列提供「全局规则」独立页签 |
| **面板与视觉** | ImGui、命令队列与全局键仲裁 | 独立面板默认启用。切换到 UMG 模式可通过 `SpfUiOrchestrator` 组织作者主外壳、Mod 页与轮盘 |

---

## 2. UI 调度器与 ModHub 面板

SPF 不强制将界面写死在 C++ 里，而是将 **UMG 视为与 Mesh/Anim/Physics 同等的一等 UE 资产**，`SPF.asi` 中的 `SpfUiOrchestrator` 只负责**跨关挂载、布局组织、焦点仲裁与双向数据总线**：

### 2.1 四种 `[UIWidget*]` 挂载模式
1. **`mode=shell`（主面板外壳 / 整套换肤）**：
   - 默认提供零逻辑、纯视觉的 `SPF_Shell_ModHub`（复用你现有的 `WBP_ModHub` + 6 个子控件与 29 张 `UTexture2D` 图标），参考 [`examples/SPF_Shell_ModHub/mod.ini`](../examples/SPF_Shell_ModHub/mod.ini)；
   - 任何 UI 美术作者均可发布 `type=ui_shell` 包，通过 `spf.ini` `[UI] active_shell=<mod_id>` 或更高 `priority=` 整套替换主面板皮肤，且所有现有 Mod 零修改自动接入新外壳；
   - 由 `IUeUmgBackend` 经 **`UGameViewportClient::AddViewportWidgetContent(ZOrder=99999)`** 跨关挂载，彻底免疫 `OpenLevel` 切关 GC、红藤博弈剧情遮罩与 `Image_DisableInput`。
2. **`mode=tab_content`（单 Mod 专属自定义 UMG 页）**：
   - 作者在自己 Mod 的 Pak 内放一个 `WBP_<Mod>Page`，选中该 Mod 时 `SpfUiOrchestrator` 通过 `CallShellMountTabContent` 将其直接嵌入当前主 Shell 的右侧 `NamedSlot`；
   - 未声明 `tab_content` 的普通 Mod 则由 Shell 依据 `ShellStandardModSnapshot` 自动用标准 `card`/`switch`/`pills` 渲染。
3. **`mode=overlay`（独立浮窗 / 快捷轮盘 / HUD）**：
   - 独立挂载至 `UGameViewportClient` 自定义 `z_order`，支持独立热键（`key=`/`modifier=`，如 `Alt+Q`）与动态显隐表达式（如 `visible=!game.in_cutscene`），参考 [`examples/Alf_CustomUI/mod.ini`](../examples/Alf_CustomUI/mod.ini)；
   - 多层输入焦点优先级统一仲裁：**`Modal (3) > Cursor (2) > Passthrough (1) > None (0)`**，确保轮盘、主面板与游戏画面互不抢焦点、绝不卡死鼠标。
4. **`mode=world_space`（3D 骨骼挂点控件）**：
   - 挂载为角色骨骼上的 `UWidgetComponent`（`mount_bone=` + `offset=`），支持 3D 交互标牌与状态浮标。

### 2.2 两条零 C++ 通信通路（作者自由选择）
- **通路 A（零蓝图自动接线 `bind.<ChildWidgetName>=...`）**：作者只画 UMG 布局并给按钮/滑块/勾选框起名（如 `Btn_Coat`、`Slider_Bust`），在 `mod.ini` 中写 `bind.Btn_Coat=cycle outer`、`bind.Slider_Bust=$morph_bust`、`bind.Btn_Dance=play Transform`、`bind.Btn_Reset=reset`。SPF 加载时扫描 `UUserWidget::WidgetTree` 自动挂钩点击/滑动事件，并在状态变更、跨包同步或热键触发时**反向同步回写控件值与文本**。
- **通路 B（纯蓝图 `BFL_SpfApi` + `SpfOn*` 回调）**：提供零 C++ 插件依赖的纯蓝图库 `BFL_SpfApi.uasset`（可由 [`tools/scripts/ue_generate_spf_api_bp.py`](../tools/scripts/ue_generate_spf_api_bp.py) 一键生成，无 SPF 时静默空操作，加载 SPF 后由 `ProcessEvent` 拦截直通事务状态机）及 `SpfOnInit` / `SpfOnParamChanged` / `SpfOnStateSync` / `SpfOnEntityCountsChanged` / `SpfOnThemeChanged` 标准推送事件。详细契约见 [作者自定义 UMG 与壳层接入指南](umg-author-guide.md)。

### 2.3 安全退化与 1:1 `WBP_ModHub` 视觉体系（ImGui Fallback + 离线 DX12 预览）
游戏内默认使用独立 D3D11 分层窗口，优先硬件加速，失败时回退 WARP。后台初始化字体和渲染表面，隐藏后等待事件。再次打开时可复用同一代配置下的合成画面，并在下一帧刷新内容。DX12 仅用于离线预览和测试。

### 2.1 整体视觉与布局结构
- **风格基调**：深邃半透明磨砂玻璃 / 亚克力底板（Acrylic Dark + 细腻 1px 描边 + 圆角层次 + 主题强调色高亮，支持全局透明度与 DPI 缩放）。
- **三段式导航布局**：
  - **左侧角色 / Mod 导航栏**（对应原 `WBP_ModTabButton`）：展示已激活的 Mod 列表（含当前场景在场高亮指示灯、角色标签、自定义缩略图或默认图标）；顶部固定入口：**「当前在场」**、**「全部角色」**、**「全局规则（Logic Mods）」**、**「快捷键总览」**、**「系统设置」**。
  - **顶部操作栏**：当前 Mod 名称/作者/版本、**一键重置（`IC_Mod_Reset`）**、**重载配置（F10）**、**全局暂停（F11）**、以及当前命中实体统计（如 `主控×1 · NPC×2 · 预览×0`）。
  - **右侧主内容区**（对应原 `WBP_ModTabContent`）：按区块顺序呈现——① **切换分组区**、② **形态键滑块区**、③ **动作与循环动画区**、④ **挂件与物理控制区**、⑤ **自定义 `[UI*]` 扩展区**。

### 2.2 三大分组控件形态（每组独立配置 `ui.style`）
支持以下 3 种分组控件形态：
1. **`card`（经典 176×200 磨砂玻璃大图标方卡）**
   - 自动流式网格排列；居中渲染高清简约线条子图标或作者自定义 PNG 缩略图；
   - 左上角显示快捷键胶囊徽章（如 `Num 1` / `Alt+1`），底部显示组名 + 当前状态文本 + 多态进度圆点；点击即循环切换，右键可弹出直选菜单或即时改键。
2. **`switch`（紧凑亚克力横向开关条）**
   - 左侧 24×24 子图标 + 组名 + 快捷键标签 + 右侧平滑胶囊 Toggle 开关，适合领结、眼镜、饰品、武器等 2 态开关。
3. **`pills`（多状态直选组 / 一键直达胶囊栏）**
   - 左侧子图标 + 组名 + 快捷键，右侧/下方横向排列所有状态按钮（如 `[完整] [去内裙] [全脱]`），高亮当前激活态，点击目标态一步到位。

### 2.3 28 套内置子图标 + 自定义 PNG 缩略图体系（零资源内嵌 DLL）
- **严格禁止将任何图片/图标/字体二进制编译进 `SPF.asi`**，`SPF.asi` 仅包含纯运行时代码。
- **沿用 UE 逻辑资源管理（`SpfResourceManager`）**：
  - 所有内置图标统一使用逻辑路径标识 `/Game/ModHub/Core/IC_Mod_<Name>`（对应 28 套部位图标 + `IC_Mod_Reset`）：
    - 服装：`clothes`, `coat`, `sleeves`, `gloves`, `dress`, `skirt`, `front_skirt`, `coattail`, `shorts`, `bra`, `panties`, `stockings`, `shoes`
    - 配饰与部件：`collar`, `ribbon`, `accessory`, `hat`, `glasses`, `hair`, `weapon`, `wings`, `tail`, `fx`
    - 身体与滑块：`chest`, `body`, `vagina`, `anus`, `morph`
    - 系统操作：`reset`（`IC_Mod_Reset`）
  - **两级解析（按需懒加载 + 代际释放）**：
    1. **优先复用 UE 托管资产（`/Game/...`）**：若目标逻辑路径已在 UE 资产系统/Pak 中存在 `UTexture2D`（如原 ModHub Pak 或作者自定义 `ToggleGroupCustomIcons`），直接通过 `IUeTextureBridge` 桥接其纹理，零磁盘重复加载；
    2. **外部松散文件目录回退（WIC 按需解码）**：当 UE 中未挂载该纹理资产时，按需从外部目录 `SPF/assets/icons/builtin/IC_Mod_<Name>.png`（内置图标，直接提取自你的 `UEModStudio` 工程无损 PNG）或 `<ModDir>/icons/<file>.png`（作者自定义缩略图）加载上传至当前面板渲染后端，F10 重载或面板释放时按代际回收 GPU 描述符。

### 2.4 其余 ModHub 核心交互功能全保留
- **形态键滑块行（`WBP_MorphSliderRow`）**：子图标 + 名称 + 滑块 + 精确数值输入 + 单项重置；若当前正被循环动画驱动，同 EFF 一样区分显示**设定值**与**实时生效值**。
- **自定义动作行（`WBP_AnimEntryRow`）**：播放 / 暂停 / 停止 + 循环开关 + 倍速滑块 + 快捷键徽章。
- **实时改键** 在快捷键页面点击「改键」后选择按键录入，或输入键名与修饰键。结果保存在 `state.ini`，保留运行时全局键优先级和在场仲裁。
- **跨包同角色同步** 使用 `sync=<channel>` 传递兼容参数，实际效果取决于目标路径、材质槽布局以及 `sync_ui_preview_with_world`。
- **显隐保护** SPF 守护已声明的槽位。第三方纯 Pak 可选择同资源镜像。对方也在写入时建议关闭镜像。

---

## 3. 目录结构与配置发现

```text
SilverPalace/Binaries/Win64/Plugins/
├── SPF.asi                          # 单一纯代码 ASI 核心调度器（零内嵌图片/字体资源）
└── SPF/
    ├── spf.ini                      # 全局玩家设置（面板热键 Insert、F10/F11、active_shell 选壳、缩放、UI预览同步开关、日志级别）
    ├── state.ini                    # 自动持久化（各角色档位、滑块值、玩家改键覆写、窗口位置）
    └── assets/
        └── icons/
            └── builtin/             # 29 套外部无损 PNG（IC_Mod_*.png，兜底 ImGui 按需懒加载，亦可被 UE Pak 路径覆写）

SilverPalace/Content/Paks/AuroraMods/
├── SPF_Shell_ModHub/                # 可选纯视觉主壳层（可选替换/增装其他 type=ui_shell 皮肤包）
│   ├── SPF_Shell_ModHub_P.pak       # 仅含纯视觉 WBP_ModHub + 29 张 IC_Mod_* 纹理，零业务逻辑
│   └── mod.ini                      # type=ui_shell + [UIWidget*] mode=shell
├── Alf_Toggle/                      # 普通角色 Mod 目录（极光一键启停）
│   ├── Alf_Toggle_P.pak/.utoc/.ucas # 100% 纯 UE 资产（可选自带自定义 WBP_* UMG 页）
│   ├── mod.ini                      # 单一权威声明与控制程序（1~3 KB，可选 [UIWidget*]）
│   └── icons/                       # 可选：自定义 PNG 子图标（或走 UE Pak /Game/... 纹理路径）
└── SPF_Global_MaterialOverride/     # 全局材质规则
    └── mod.ini                      # type=logic + [MaterialOverride*]
```

### 声明与第三方 Pak

读取已启用的 `AuroraMods/<ModDir>/mod.ini` 和 `_SPF/logic/<名称>/mod.ini`。旧版生成的文件保留原样并继续生效。运行时不解析 Pak、IoStore 或 PDA 来自动生成声明。对未声明的纯 Pak，支持在观察到蓝图显隐后按资源路径镜像后续状态。没有可确认的快捷键声明时，使用作者的控制界面。

---

## 4. `mod.ini` v1 完整协议规范

遵循 **稀疏声明（未启用节全部省略）** 与 **EFF 编译型控制程序语法**（支持 `;` 注释、多行缩进 `code=`/`do=`、表达式与字节码预编译）。

### 4.1 节类型一览

| 节前缀 | 作用域 | 用途 |
| :--- | :--- | :--- |
| `[Mod]` | 必选 | `format=1`、`id`、`name`、`author`、`version`、`type=mod\|logic\|ui_shell`、`controls=ini`、`sync=<channel>`、`icon=<内置名或PNG路径>` |
| `[Target*]` | 角色 Mod 必选 | 逻辑路径命中：`meshes=`（逗号/多行列表，同结构多变体一对多复用同一配置）、`mesh_names=`（可选短名兜底） |
| `[ToggleGroup*]` | 可选 | **ModHub 原生切换组语法糖**（编译期自动展开为标准 `$变量` + `[SectionBind]` + `[Key]` + `[UI]`）：支持 `label`、`icon`（内置 28 图标或 `icons/*.png`）、`ui.style=card\|switch\|pills`、`key`、`modifier`、`default`、`managed=`、`state.N.label`、`state.N.hide`、`state.N.mat_scalar`、`state.N.morph`、`state.N.physics`、`state.N.attach` |
| `[Parameter*]` | 可选 | EFF 通用参数：`variable=$x`、`type=float\|int\|bool`、`default`、`min/max`、`ui.min/ui.max`、`ui.type`、`icon`、`public`、`persist`、`reload=preserve\|reset`、只读派生 `value=` |
| `[Morph*]` | 可选 | 形态键快捷声明：`channel`、`variable=$x`、`label`、`icon`、`min/max/default`（兼容独立 `[Binding*]` 写法） |
| `[Physics*]` | 可选 | 主 Mesh 作者纯物理/约束 PPABP 挂载：`ppabp=/Game/..._C`、`phase=auto\|pre\|post\|both\|replace`、`when=<expr>`、`allow_when_disabled=true\|false`、`reset_on_teleport=true` |
| `[PhysicsProfile*]` | 可选 | **UE 原生物理节点配置**（零自研布料求解器）：`backend=kawaii\|anim_dynamics\|rigid_body`、`damping`、`stiffness`、`world_damping`、`preview_world_damping`、`limit_angle`、`radius`、`chain`、`chain_depth`，供 `[Rule*]` 的 `do=simulate <Profile>` 动态驱动/原地覆写 UE 原生节点 |
| `[Attach*]` | 可选 | 独立带骨部件或特效自动挂载：`mesh=/Game/...`、`static_mesh=/Game/...` 或 `niagara=/Game/...`、`mount_bone=spine_03`、`copy_pose=false\|true`、`offset=x,y,z,p,y,r,sx,sy,sz`、`loop_anim=`、`ppabp=`、`visible=<expr>`、`icon`、`key`；Niagara 支持 `niagara.<Param>=<expr>` / `niagara.vec.*` / `niagara.color.*`、纯蓝图零新 AOB 地面射线感知（`niagara.ground_trace=true`、`niagara.ground_trace_offset=x,y,z`、`niagara.ground_trace_dist=500`、`niagara.ground_trace_interval=0.05`，自动推送 `User.SpfHasGround` / `User.SpfGroundOffsetZ` / `User.SpfGroundNormal`）以及官方模板克隆覆写（`niagara.clone`、`niagara.sub_image`、`niagara.mat.*`、`niagara.curve_scale.<Name>`、`niagara.mesh*`） |
| `[Animation*]` | 可选 | **100% UE 原生动画资产**：`asset=/Game/.../AS_xxx`（`UAnimSequence` / `UAnimMontage`）、`mode=full\|layered_bone\|additive\|morph_only`、`root_bones=`、`phase=pre`、`loop`、`rate`、`auto`、`label`、`key` |
| `[Interact*]` | 可选 | 骨点或骨段的屏幕投影热区（无消费 Mod 时跳过鼠标检测）：`bone`/`bone_b`、`offset`、`radius`、`button`、`require_cursor`、`capture=drag`、`drag_space`、`max_distance`、`spring_stiffness`、`spring_damping`、`priority`、`enabled=<expr>` |
| `[Spring*]` | 可选 | 1D 标量 L-stable 二阶信号滤波器（平滑 Morph / 交互值，非布料引擎）：`variable=$x`、`input=<expr>`、`stiffness`、`damping`、`min/max` |
| `[Key*]` / `[Event*]` | 可选 | 输入绑定：`key`、`modifier`、`type=cycle\|press\|release\|hold`、`action=` |
| `[Action*]` | 可选 | 编译型命令块 `code=`（支持赋值、`let`、嵌套 `if/elseif/else/endif`、`call`、`play/pause/stop`、`transition`、`simulate`） |
| `[Rule*]` | 可选 | 统一事件/持续绑定规则：`scope=mod\|global`、`priority`、`on=`（含 `interact.press/drag/release`）、`target=`、`match=`（骨骼通配路径）、`phase=`、`where=`、`when=`、`do=` |
| `[Transition*]` | 可选 | 材质过渡（如换装消融）：`seconds`、`show=begin\|end`、`hide=begin\|end`、`progress=<ScalarParam>`、`from/to`、`scalar.*`、`vector.*` |
| `[UIWidget*]` | 可选 | **作者自定义 UE UMG 挂载声明**：`widget=/Game/.../WBP_X.WBP_X_C`、`mode=shell\|tab_content\|overlay\|world_space`、`priority`、`z_order`、`input=none\|passthrough\|cursor\|modal`、`key`/`modifier`、`visible=<expr>`、`mount_bone`/`offset`、零蓝图双向绑定 `bind.<ChildWidgetName>=$var\|cycle\|set_group\|set\|call\|play\|stop\|reset` |
| `[UI*]` | 可选 | 声明式标准控件布局（由默认 Shell 或兜底 ImGui 渲染）：`type=group\|row\|tabs\|tab\|card\|switch\|pills\|slider\|number\|checkbox\|button\|text`、`parent`、`order`、`icon`、`visible`、`enabled` |

### 4.2 最小化角色 Mod 示例（由 Blender `UEModStudio` 自动生成，约 700 B）

```ini
[Mod]
format=1
id=Alf_Default_Toggle
name=阿芙 - 默认换装
sync=alf
icon=clothes

[TargetAlf]
meshes=
    /Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01,
    /Game/ArtRes/CharRes/NPC/Class_S/AlfNPC/Role/Meshes/SK_AlfNPC_Body01

[ToggleGroupOuter]
label=外套与裙摆
icon=coat
ui.style=card
key=NumPad1
modifier=None
default=0
managed=2, 3, 5
state.0.label=完整
state.0.hide=
state.1.label=脱外套
state.1.hide=2
state.2.label=轻装
state.2.hide=2, 3, 5

[ToggleGroupRibbon]
label=蝴蝶结
icon=icons/ribbon_thumb.png
ui.style=switch
key=NumPad2
managed=7
state.0.label=显示
state.0.hide=
state.1.label=隐藏
state.1.hide=7

[MorphBust]
channel=Morph_Bust
label=胸围
icon=chest
min=0.0
max=1.0
default=0.0
```

> [!TIP]
> **为什么设计 `[ToggleGroup*]` 和 `[Morph*]` 语法糖？**  
> 它们在编译期自动展开为标准 `[Parameter*]` + `[Key*]` + `[Rule*]` + `[UI*]`（变量名可预测，如 `$group_outer`），这样：  
> 1. 90% 的普通 Mod 配置极其短小直观，完美保留 ModHub 的 `card`/`switch`/`pills` 和子图标属性；  
> 2. 高级作者依然可以直接在同一个 `mod.ini` 里追加 `[Rule*]` / `[Action*]` / `[Transition*]` 引用 `$group_outer` 实现“切换款式时同步播动画 + 溶解过渡 + 开关物理”！

---

## 5. UE 5.4 运行时关键子系统设计

### 5.1 组件发现、多实例隔离与非塌陷白名单（Entity Registry）

- 正常运行由组件生命周期事件触发绑定（`OnRegister` / `OnUnregister` / `SetSkinnedAssetAndUpdate` / `SetSkeletalMesh`），并在 4096 槽无锁 3 模式白名单保护下实现纳秒级跳过：模式 0（关闭）、模式 1（严格 Mod 目标白名单）、模式 2（全局规则启用时快速放行 Mod 目标、零分配过滤武器/道具/特效与非角色部位，避免性能塌陷）。
- 每次补查最多访问 16,384 个对象槽，按 1 毫秒软预算提前让出游戏线程。生命周期回调齐全且补查完成后停止轮询。
- 组件登记时记录 `actor_name`、`role`（`player` / `boss` / `npc` / `cutscene` / `ui` / `world`）与对象身份 `(ue_obj_index, ue_obj_serial)`；支持 `[Mod] instance_scope=shared|per_role|per_instance`、`priority=` 与上下文表达式 `target.is_player` / `target.role` / `target.actor_name` / `target.mesh`（`==` 精确大小写不敏感匹配，`~=` 通配符匹配），允许同一模型（如灰姑娘 Boss 与主控）按角色隔离控制。
- 多 Mod 叠挂同一组件时，按 `(priority ASC, mod_id ASC)` 确定性顺序进行组件级合成：Section 显隐采用 hide-wins 合并、材质槽协同重组（消融/全局规则/单 Mod 退出不互相踩坏）、`OwnedAnimation` 按 Slot 精准抢占、`[MPC*]` 按优先级先占先得。
- 热重载由后台工作线程通过单句柄 `ReadDirectoryChangesW(..., bWatchSubtree=TRUE)` 监控无限目录并异步完成 INI 扫描与编译，再由 GameThread 原子切换代际并执行 3-way 持久化合并；同目录编译失败保留上一有效代际。

### 5.2 可组合动画、物理与新增骨骼管线

- 动画资产由游戏的主 AnimInstance 播放（Montage 使用自身插槽，Sequence 经 `PlaySlotAnimationAsDynamicMontage` 接入目标 Slot），按 Slot 精确抢占并同步更新 `anim.<Name>.playing` 播放状态。
- 后处理蓝图支持**可组合多槽架构**：主槽通过 `SetOverridePostProcessAnimBP` 按多 Mod `priority` 仲裁，且无 `[Physics*]` 的叠挂 Mod 绝不覆盖已有作者物理；在 `UnifiedPPABP` 中预留 3 个标准 `UAnimGraphNode_LinkedAnimGraph` 命名槽（`SpfActionLayer` / `SpfPrePhysicsAddon` / `SpfPostPhysicsAddon`），运行时经 `LinkAnimGraphByTag` 挂接多套正交附加层。
- `[PhysicsProfile*]` 与 `[Rule*]` 按 `priority` 排序并执行节点级独占仲裁（高优先级规则声明目标 `KawaiiPhysics` 节点后，低优先级规则不再覆盖同一节点）；`ReinitPostProcessAnimInstance` 内对 CDO `ExcludeBones` 采用即时改写+当场恢复，杜绝跨角色污染。
- 交互通过屏幕空间骨点/骨段命中并结合相机射线深度裁决（前景角色优先，>15 cm 深度差胜出），弹簧处理输入，`[AnimVar*]` 向蓝图传递标量或向量。[示例](../examples/Hand_Interaction/mod.ini)展示了右手拖动和挥手。

### 5.3 性能、GC 稳定性、观测性与抗版本更新架构

为了在 **每帧 2 万~5 万次 `ProcessEvent`、频繁切关 GC 与游戏版本迭代** 下同时保证 **极低帧耗、零悬空指针闪退与最小维护成本**，`SPF.asi` 采用四根独立加固支柱：

```mermaid
flowchart TD
    subgraph P1["支柱 1: O(1) 零分配 ProcessEvent 快路径 (<2 ns)"]
        PE_IN["UE ProcessEvent(obj, ufunc, params)"] --> IDX["读 ufunc->NamePrivate.ComparisonIndex (4B)"]
        IDX --> HIT{"命中 5 类目标/BFL 索引?"}
        HIT -- "是" --> DISPATCH["反射参数编解码 + 事务路由"]
        HIT -- "否" --> NEG{"命中 2048 槽直映负缓存?"}
        NEG -- "99.99% 命中" --> PASS["零分配直接放行"]
        NEG -- "首次冷未命中" --> CLASSIFY["单次 FName 分类并写入正/负缓存"]
    end

    subgraph P2["支柱 2: FUObjectArray 验活弱引用 (零 GC 闪退)"]
        CACHE["MID / WidgetTree 子控件缓存 (UeWeakObjectHandle)"] --> CHECK["O(1) 查 GUObjectArray[Index]"]
        CHECK --> VERIFY{"Ptr 匹配 && SerialNumber 匹配 && 非 Garbage?"}
        VERIFY -- "存活" --> USE["安全执行反射调用"]
        VERIFY -- "已回收/复用" --> EVICT["自动驱逐脏缓存并安全跳过"]
    end

    subgraph P3["支柱 3: 严格单写者 GameThread 命令队列"]
        WND["Win32 WndProc (只读热键判定 + EnqueueRawKeyEvent)"] --> Q["互斥锁队列 (RawKey + UiPanelEvent)"]
        DX12["独立面板线程 / ImGui (只读快照 + EnqueueUiEvent)"] --> Q
        Q --> GT["GameThread Tick 唯一提交点 (状态机 + UObject/UMG/MID)"]
    end

    subgraph P4["支柱 4: 四级抗版本更新符号解析"]
        S1["1. 外部 Loader 注入 (SpfBindUeSymbols)"] --> S2["2. ue54_offsets.ini 显式 RVA"]
        S2 --> S3["3. 只读 AOB 特征码自动扫描 (支持 RIP 相对寻址)"]
        S3 --> S4["4. 优雅降级: 缺失符号写入 spf.log 并自动退化至 ImGui 兜底"]
    end
```

#### ① 零分配 `O(1)` `ProcessEvent` 热路径过滤
- `OnPreProcessEvent` / `OnPostProcessEvent` 在热路径绝不构造 `std::string` 或加锁：
  - 先读取 `ufunc->NamePrivate.ComparisonIndex`（单个 `int32_t`），与 5 个高频函数槽（`ShowMaterialSection`、`ShowAllMaterialSections`、`OnClicked`、`OnValueChanged`、`OnCheckStateChanged`）及 `BFL_SpfApi` 索引缓存比对；
  - 未命中时查 2048 槽直接映射负缓存 `non_spf_fn_cache_[idx & 2047] == idx`，99.99% 的游戏原生 `ProcessEvent` 直接 3 条指令跳过；
  - 仅对每个全新未见过的 `UFunction` 执行一次冷分类并永久入表，稳态每帧额外开销 `< 0.1 ms`、零堆分配。

#### ② 6 字段零序号 ABA 防护弱引用与 SEH 熔断（彻底免疫切关 GC 与偏移漂移闪退）
- 所有缓存的 `UMaterialInstanceDynamic*`、组件与 UMG 控件均封装为 **`UeWeakObjectHandle`**（记录 `object_index`、`serial_number`、`expected_ptr`、`expected_class`、`expected_outer`、`expected_name_idx`），并拒绝 `AsyncLoading` / `Garbage` / `Unreachable` 标志位；即使 UE 未分配 `SerialNumber`（`serial == 0`）也能识别槽位复用。
- 被 SPF 接管或替换的材质槽通过引用计数 `RootSet` 标志位钉住，防切关 GC 回收；反射桥接与原生物理直写均包覆 SEH 熔断器（`morph_compat_tripped` / `physics_bridge_tripped`），异常时自动停用危险路径并在设置页与诊断快照中告警。
- 日志写入在 4 MB 自动轮转至 `spf.previous.log` 并上报突增丢行计数；独立面板支持快捷键冲突高亮与一键导出 `_SPF/diagnostics_dump.txt`。

#### ③ 全链路单写者线程边界与 Loader Lock 防护
- **Loader Lock 防护**：`DllMain(DLL_PROCESS_ATTACH)` 仅启动轻量工作线程，绝不在加载器锁内执行文件读写、日志打开或挂钩；
- **严格单写者 GameThread**：
  - `Win32 WndProc` 仅通过只读判定决定是否吞掉按键，将物理按键事件推入 `pending_raw_keys_` 队列；
  - `独立面板线程 / ImGui` 仅读状态快照，将面板点击推入 `pending_ui_events_` 队列；
  - `OnGameThreadTick` 是唯一消费队列、变更 `SpfStateStore` 与操作 UE `UObject` 的提交点；
  - 动画工作线程仅访问只读不可变帧快照；窗口失焦、文本输入或 F11 暂停时自动清键防卡死。

#### ④ 四层抗版本更新与零重编策略
- **角色 Mod / UMG 皮肤包层**：纯 UE 资产 Pak + 1 KB `mod.ini` + 零 C++ 依赖 `BFL_SpfApi`，游戏小/中版本更新时**玩家手里的全部 Mod Pak 无需重打**；角色显示名直接从 UE 资产路径与骨架短名动态提取，不维护任何容易过时的离线角色字典。
- **游戏语义数据层（[game_profile.ini](../config/game_profile.ini) + `game_profile.user.ini`）**：将所有游戏特定路径与参数（半透明/消融母材质路径、`morph_usage_bit`、`[AntiFade]` 镜头防虚化系统/配置字段/CVar/MPC 规则、`[HideUid]` 可见 UID 控件抑制规则）彻底外置到带 `profile_version` 版本号的 `game_profile.ini`，并支持同目录 `game_profile.user.ini` 叠加个人自定义项（含可选别名与增量规则）且自动被 `ReadDirectoryChangesW` 监控热重载。游戏更新改名了某个材质路径、防虚化字段或 UID 控件时，仅改 INI 按 `F10` 即可恢复，零 DLL 重编。
- **UE 引擎 ABI 自适应层（[ue54_offsets.ini](../config/ue54_offsets.ini)）**：按 **外部 Loader 注入 (`SpfBindUeSymbols`) → 显式 `rva_*` → 只读 AOB 特征码自动扫描 (`pattern_*` + RIP 相对位移解算) → 运行时动态反射校准** 四级解析：
  - 启动时基于 CoreUObject 继承链自动校准 `UStruct::SuperStruct` / `Children` / `ChildProperties`、`FField` 偏移、以及 `USkeletalMeshComponent` / `USkinnedMeshComponent` 关键成员与 VTable 槽位，并对导出到 `_SPF/diagnostics_dump.txt` 的字段做实时快照记录；
  - 若特征码失效或字段偏移调整，仅需更新外部 1 KB `ue54_offsets.ini` 即可恢复，无需重新编译 `SPF.asi`；
  - 极端大版本升级（如 UE 5.4 → 5.6）若部分可选能力暂未就绪，通过 SEH 熔断器与诊断快照精确上报并安全降级，绝不拖垮游戏进程。
- **生产构建标准**：多 TU 模块化编译，静态链接 CRT（`/MT /W4 /WX /std:c++17`），零警告零内嵌资源。

---

## 6. 历史设计目标（不作为当前能力承诺）

| 阶段 | 核心交付 | 验收标准 |
| :--- | :--- | :--- |
| **Phase 1：SPF 内核 + ModHub UI + 核心显隐闭环** | • 移植/精简 EFF 编译型 `mod.ini` 控制核心<br>• DX12 ImGui Overlay + **完整 ModHub 磨砂玻璃 UI（`card`/`switch`/`pills` + 28 内置子图标 + `icons/*.png` + 实时改键 + 一键重置）**<br>• `USkinnedMeshComponent` 生命周期发现 + `ShowMaterialSection` 防闪回 + `SetMorphTarget`<br>• 只读兼容存量 7 个 `PDA_ModConfig` 包 + F10 热重载 | 主控、NPC、红藤博弈荷官、过场剧情、UI 预览全部第 0 帧同步；`UIOnly` 下热键与 `F8` 面板 100% 可用；脱战 0 帧零闪回；旧 Mod 包零修改直接跑通 |
| **Phase 2：动画、物理串联、全局原生物理与 3D 交互** | • `AnimChain Bridge`（`pre`/`post`/`both`/`replace` + `ResetDynamics`）与全局 UE 原生物理注入（`[PhysicsProfile*]`）<br>• `[Attach*]` 自动挂件（独立 SK & Niagara VFX）<br>• `[Animation*]`（100% UE 原生 `UAnimSequence`/`UAnimMontage`）<br>• `SkinnedMeshCompositor` 3 层仲裁与 `[Transition*]` 溶解过渡<br>• `[Interact*]` 骨骼投影鼠标交互 & `[Spring*]` 1D 标量信号滤波 | 每组件一个作者后处理槽，最后启用的声明优先。保留原逻辑需要兼容动画图。可按需配置 UE 原生节点，按键播放动作或切换材质 |
| **Phase 3：`UEModStudio` Blender 插件联动升级** | • `exporter.py` 支持一键导出 `mod.ini` + `icons/*.png` + 纯资产 Pak（可选剥离 `ABP_ModBridge` 与 Chunk 98）<br>• 支持 Blender 二次导入/再导出无损保留手写 `[Rule*]`/`[Action*]`<br>• 集成纯物理 PPABP 模板（原生 `AnimDynamics`/`RigidBody` 及对齐版 `KawaiiPhysics` Stub） | 作者在 Blender 用熟悉的可视控件点导出，直接产出轻量化 SPF Mod 目录，无需手写一行 INI |
