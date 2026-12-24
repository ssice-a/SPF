# SPF 自定义 UMG 资产与调度器开发指南

`SPF.asi` 是纯粹的 **UE 5.4 调度器 / 宿主 / 数据总线**，不绑死任何特定界面样式。作者可以自由在 UE 5.4 编辑器里制作任意 **UMG 资产（`UUserWidget`）**，通过 `mod.ini` 的 `[UIWidget*]` 交给 SPF 统一加载、跨关挂载、输入仲裁与状态同步。

作者自定义 `WBP_*` 面板与 SPF 自带的独立主控制台共享同一份 `SpfStateStore` 真相源，**天然双向实时同步，零冲突**。

---

## 1. 目录结构与基本挂载示例

将你的 Pak 资产与声明式 `mod.ini` 放在同一个 Mod 文件夹下即可（极光启动器会自动托管）：

```text
AuroraMods/
└─ YourChar_CustomUI/
   ├─ mod.ini
   ├─ pakchunk95001-YourChar_P.pak
   ├─ pakchunk95001-YourChar_P.ucas
   └─ pakchunk95001-YourChar_P.utoc
```

在 `mod.ini` 中通过 `[UIWidget*]` 挂载：

```ini
; 挂载作者独立自定义 UMG 面板（按 / 键开关，剧情过场自动隐藏，打开自动出鼠标）
[UIWidgetAtelier]
widget=/Game/Mods/AlfAtelier/WBP_AlfAtelier.WBP_AlfAtelier_C
mode=overlay
z_order=99995
input=cursor
key=Slash
visible=!game.in_cutscene
```

---

## 2. 四种挂载模式（`[UIWidget*]` `mode=`）

| `mode=` | 挂载位置与生命周期 | 典型用途 |
| :--- | :--- | :--- |
| **`overlay`** | 独立挂在 `UGameViewportClient` 指定 `z_order` 层 | 快捷换装轮盘、独立浮窗、实时动作按钮条。支持 `key=`/`modifier=` 热键开关与 `visible=<expr>` 条件显隐 |
| **`tab_content`** | 自动实例化并**嵌入当前激活 Shell 的右侧内容槽** | 单个角色 Mod 的专属定制页面（带立绘、动画特效、特殊布局）。未声明 `tab_content` 的普通 Mod 自动走 Shell 的标准行模板渲染 |
| **`shell`** | `UGameViewportClient::AddViewportWidgetContent(ZOrder=99999)`（跨 `OpenLevel` 永不销毁，无视主 UI 隐藏与 `Image_DisableInput`） | 整套主面板外壳 / UI 换肤包（显式配置 `ui_frontend=umg_shell` 时生效）。支持 `spf.ini` `[UI] active_shell=` 切换或按 `priority` 仲裁 |
| **`world_space`** | 挂载到目标角色骨骼的 3D `UWidgetComponent`（`mount_bone=` + `offset=`） | 跟随角色 3D 空间的提示牌或交互标点 |

### 输入与鼠标焦点仲裁（`input=`）
SPF 在所有当前可见的 Shell 与 Overlay 之间自动取最高优先级：`modal > cursor > passthrough > none`：
- `none`：纯展示（`HitTestInvisible`），完全不拦截键鼠；
- `passthrough`：悬停控件时响应点击，空白处透传给游戏；
- `cursor`：显示光标，点击命中控件消费，不锁死其他普通热键；
- `modal`：完整面板模式（独占键鼠焦点，`ESC` 关闭，抑制角色游玩热键防误触）。

---

## 3. 两种零 C++ 双向通信方式（可自由混用）

### 方式 A：零蓝图自动接线（`bind.<控件名>=<命令|$变量>`）
纯美术/界面设计师无需连任何蓝图节点，只需在 UMG Designer 里给控件起好名字并在 `mod.ini` 里声明：

```ini
[UIWidgetAlfPage]
widget=/Game/ModContent/Alf/UI/WBP_AlfCustomPage.WBP_AlfCustomPage_C
mode=tab_content
bind.Slider_Bust=$morph_bust        ; 滑块/复选框与 $morph_bust 双向自动同步
bind.Check_Cape=$cape_on
bind.Btn_Coat=cycle outer           ; 若按钮已在蓝图中绑定事件，也可配合事件接线
bind.Btn_Light=set_group outer 2
bind.Btn_Glow=set $glow 1.0
bind.Btn_Combo=call ActionDressUp
bind.Btn_Dance=play Transform
bind.Btn_Stop=stop Transform
bind.Btn_Reset=reset
```

> **UE 5.4 实机说明**：`bind.<Slider/CheckBox>=$var` 的双向视觉回显（`SetValue` / `SetIsChecked`）在 UE 5.4 中原生可用；但对于完全未绑定蓝图事件的 `UButton`，UE 5.4 `UButton::OnClicked.Broadcast()` 不会发出任何 `ProcessEvent`，因此**按钮点击交互推荐统一使用下方方式 B 的 `BFL_SpfApi` 空壳蓝图函数**。

### 方式 B：纯蓝图空壳函数库 `BFL_SpfApi` + `SpfOn*` 推送事件（推荐）
不需要任何 C++ 头文件或插件依赖！作者既可以用 `tools/scripts/ue_generate_spf_api_bp.py` 生成 `/Game/SPF/Core/BFL_SpfApi`，也可以在任意 UE 5.4 工程里手动新建名为 **`BFL_SpfApi`** 的 **Blueprint Function Library**，仅添加空函数体（配置对应输入引脚直接连到 `Return Node`）。

SPF 在加载 `WBP_*` 时会自动发现 `Default__BFL_SpfApi`，为其注入 `FUNC_Native` 并挂接 `UFunction->Func` 实时截获执行；**即使玩家未安装 `SPF.asi`，调用这些空函数也 100% 安全无报错**。

#### UMG → SPF（调用 `BFL_SpfApi` 静态函数）
| 函数名 | 输入参数（名称与类型需一致） | 作用 |
| :--- | :--- | :--- |
| `SpfSetParam` | `ModId` (String), `VarName` (String), `Value` (Float) | 事务修改任意 `$var` 并持久化、自动广播 `sync` 通道 |
| `SpfCycleGroup` | `ModId` (String), `GroupId` (String) | 循环切换指定 ToggleGroup |
| `SpfSetGroupState` | `ModId` (String), `GroupId` (String), `StateIndex` (Integer) | 直达指定状态索引 |
| `SpfRunAction` | `ModId` (String), `ActionId` (String) | 执行编译型 `[Action*]` |
| `SpfPlayAnim` / `SpfStopAnim` | `ModId` (String), `AnimId` (String) | 播放 / 停止 UE 原生动画 |
| `SpfResetMod` | `ModId` (String) | 一键恢复该 Mod 默认状态 |
| `SpfSelectMod` | `ModId` (String) | 切换主 Shell 当前选中的 Mod 标签 |
| `SpfSetPanelOpen` | `bOpen` (Boolean) | 打开 / 关闭主 Shell |
| `SpfToggleOverlay` | `ModId` (String), `WidgetId` (String) | 开关指定 `mode=overlay` 浮窗 |
| `SpfSendCommand` | `CommandLine` (String) | 万能命令行（例：`"set AlfAtelier_SPF $sheer 0.7"`、`"close"`） |

#### 蓝图连线示例（输入方向）
```text
[OnClicked (Btn_Dress)]       ──▶ [SpfCycleGroup]
                                     ├─ ModId   = "AlfAtelier_SPF"
                                     └─ GroupId = "dress"

[OnValueChanged (Bar_Sheer)]  ──▶ [SpfSetParam]
     └─ Value ──────────────────▶    ├─ ModId   = "AlfAtelier_SPF"
                                     ├─ VarName = "$sheer"
                                     └─ Value   = Value
```

---

## 4. SPF → UMG 视觉同步与高亮回调

不需要把 UI 高亮逻辑写进 INI！在你的 `WBP_*` 蓝图事件图表中按需新建以下 **Custom Event**（无需继承特定基类，事件名与参数对齐即可）：

| Custom Event 名称 | 参数（名称与类型） | 触发时机 |
| :--- | :--- | :--- |
| `SpfOnInit` | `ModId` (String) | 控件首次被 SPF 实例化并挂载后 |
| `SpfOnParamChanged` | `VarName` (String), `Value` (Float) | 本 Mod 或同 `sync` 通道任意参数变更时（来自本面板 / `Insert` 面板 / 快捷键） |
| `SpfOnStateSync` | `StateCsv` (String), `Count` (Integer) | 首次挂载、面板打开及 `F10` 热重载后全量同步（每行格式 `$var=value`） |
| `SpfOnEntityCountsChanged` | `WorldCount`, `NpcCount`, `CutsceneCount`, `UiCount` (Integer) | 场景在场实体数变化时 |
| `SpfOnThemeChanged` | `bLightMode` (Boolean), `UiScale` (Float) | 切换浅色 / 深色主题或 UI 缩放比例时 |

#### 蓝图连线示例（视觉高亮与文字刷新）
```text
[Custom Event: SpfOnParamChanged]
  ├─ VarName (String)
  └─ Value   (Float)
        │
        ▼
  [Switch on String (VarName)]
   ├─ "$group_dress" ──▶ 按 Value==1 切换按钮高亮色 / 播放 UMG 动效
   └─ "$sheer"       ──▶ Bar_Sheer.SetValue(Value) ──▶ Num_Sheer.SetText(Format("{0}%", Round(Value*100)))
```

> **防回环提示**：UE `USlider::SetValue` 本身不会递归触发 `OnValueChanged`；若你的自定义控件存在回环风险，加一个 `bSyncingFromSpf` 布尔保护即可。

#### 整套外壳皮肤契约（仅 `mode=shell` 作者需要实现）
| 事件名 | 参数 | 作用 |
| :--- | :--- | :--- |
| `SpfShellSetVisible` | `bVisible` (Boolean) | 显示 / 隐藏主外壳（可接 UMG 淡入淡出动画） |
| `SpfShellRefreshMods` | `ModIds` / `Names` / `InScene` / `SelectedId` | 刷新左侧 Mod 列表与在场绿点 |
| `SpfShellMountTabContent` | `ModId` (String), `CustomWidget` (`UUserWidget*`) | 若 `CustomWidget != nullptr` 则嵌入作者专属 UMG 页面；否则展示标准模板容器 |
| `SpfShellSyncStandardModView` | `JsonOrStructSnapshot` (String) | 填充普通 `mod.ini` Mod 的卡片 / 开关 / 胶囊 / 滑块 / 动作行 |
