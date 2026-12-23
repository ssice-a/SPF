# SPF 作者自定义 UMG 面板接入指南（UE 5.4 SDK 规范）

SPF（Silver Palace Framework）将 **离线 UE 美术/UMG 资产** 与 **运行时状态/同步/持久化逻辑** 彻底解耦：
- 作者只需要在 UE 5.4 编辑器里做 **纯界面排版、高亮样式、文字动效**；
- **状态变量、按键切换、`state.ini` 持久化、剧情/红藤博弈/NPC/过图/战斗结束重置全场景同步、屏幕内过滤、光标与输入模式托管** 全部由 `SPF.asi` 自动承担；
- 作者的自定义 `WBP_*` 面板与 SPF 自带的 `INS` 面板共享同一份 `SpfStateStore` 真相源，**天然双向实时同步，零冲突**。

---

## 一、目录结构

将你的 Pak 资产与声明式 `mod.ini` 放在同一个 Mod 文件夹下即可（极光启动器会自动托管）：

```text
AuroraMods/
└─ YourChar_CustomUI/
   ├─ mod.ini
   ├─ pakchunk95001-YourChar_P.pak
   ├─ pakchunk95001-YourChar_P.ucas
   └─ pakchunk95001-YourChar_P.utoc
```

---

## 二、`mod.ini` 挂载作者面板与快捷键

支持三种挂载模式：
- `mode=overlay`：独立浮窗 / 快捷轮盘（可自定义快捷键唤起，`input=cursor` 自动弹出鼠标指针，关闭自动恢复 3D 镜头）。
- `mode=tab_content`：嵌入 UMG 主外壳的右侧专属页面。
- `mode=shell`：整套主外壳皮肤替换。

```ini
[Mod]
format=1
id=AlfAtelier_SPF
name=阿芙高定工坊
author=YourName
version=1.0.0
sync=alf

[TargetMesh]
meshes=/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01

[ToggleGroupDress]
id=dress
label=连衣裙
managed=2
default=0
key=NumPad1
state.0.label=显示
state.0.hide=
state.1.label=隐藏
state.1.hide=2

[ParameterSheer]
variable=$sheer
label=透肉度
type=float
min=0.0
max=1.0
default=0.35
persist=true

[MaterialOverrideSilk]
slot=3
scalar.Opacity Translucent Value=$sheer

; 挂载作者独立自定义 UMG 面板（按 / 键开关，剧情过场自动隐藏，打开自动出鼠标）
[UIWidgetAtelier]
widget=/Game/Mods/AlfAtelier/WBP_AlfAtelier.WBP_AlfAtelier_C
mode=overlay
z_order=99995
input=cursor
key=Slash
visible=!game.in_cutscene
```

> **提示**：`input=` 支持 `cursor`（Game+UI，出鼠标且保留游戏按键）、`modal`（UI Only 独占键盘鼠标）、`passthrough`（纯 HUD 不抢鼠标）。

---

## 三、作者面板如何控制 SPF

### 推荐方式：蓝图调用空壳函数库 `BFL_SpfApi`（100% UE 5.4 蓝图 VM 实机拦截）

不需要任何 C++ 头文件或插件依赖！作者只需在自己的 UE 5.4 工程中新建一个普通 **Blueprint Function Library**，命名为 **`BFL_SpfApi`**（任意路径，如 `/Game/Mods/SPF/BFL_SpfApi`），在里面添加以下**空函数体**（仅配置输入引脚并直接连到 `Return Node`）。SPF 会自动为其注入 `FUNC_Native` 并挂接 `UFunction->Func`，蓝图连线点击即刻被 SPF 截获执行，且在未安装 `SPF.asi` 时安全无报错：

> **关于零蓝图 `bind.*`（Way A）的说明**：`bind.<Slider/CheckBox>=$var` 的双向视觉回显（`SetValue` / `SetIsChecked`）在 UE 5.4 中原生可用；但对于完全未绑定蓝图事件的 `UButton`，UE 5.4 `UButton::OnClicked.Broadcast()` 不会发出任何 `ProcessEvent`，因此按钮点击交互请统一在蓝图中连到下表 `BFL_SpfApi` 空函数节点！

| 函数名 | 输入参数（名称与类型必须一致） | 作用 |
|---|---|---|
| `SpfSetParam` | `ModId` (String), `VarName` (String), `Value` (Float) | 修改任意 `$var` 参数并持久化 |
| `SpfCycleGroup` | `ModId` (String), `GroupId` (String) | 循环切换显隐分组 |
| `SpfSetGroupState` | `ModId` (String), `GroupId` (String), `StateIndex` (Integer) | 切换到指定状态索引 |
| `SpfRunAction` | `ModId` (String), `ActionId` (String) | 触发 `mod.ini` 中声明的 `[Action*]` |
| `SpfPlayAnim` | `ModId` (String), `AnimId` (String) | 播放动画 |
| `SpfStopAnim` | `ModId` (String), `AnimId` (String) | 停止动画 |
| `SpfResetMod` | `ModId` (String) | 一键恢复默认值 |
| `SpfSendCommand` | `CommandLine` (String) | 万能命令行（例：`"set AlfAtelier_SPF $sheer 0.7"`） |

> 即使玩家未安装 `SPF.asi`，调用这些空函数也安全无崩溃；安装 `SPF.asi` 后，SPF 会在 `CreateUserWidget` 加载你的 `WBP_*` 时自动发现并 Hook `Default__BFL_SpfApi`，实时拦截并执行全场景同步。

#### 蓝图连线示例（输入方向）
```text
[OnClicked (ActionTogDress)] ──▶ [SpfCycleGroup]
                                    ├─ ModId   = "AlfAtelier_SPF"
                                    └─ GroupId = "dress"

[OnValueChanged (BarSheer)]  ──▶ [SpfSetParam]
     └─ Value ─────────────────▶    ├─ ModId   = "AlfAtelier_SPF"
                                    ├─ VarName = "$sheer"
                                    └─ Value   = Value
```

---

## 四、作者面板如何做按钮高亮、百分比文字与动效（SPF → UI 回调）

**不需要把 UI 高亮写进 INI！** 在你的 `WBP_*` 蓝图事件图表中新建以下任意 **Custom Event**（无需继承特定基类，事件名和参数名对齐即可）：

| Custom Event 名称 | 参数（名称与类型） | 触发时机 |
|---|---|---|
| `SpfOnInit` | `ModId` (String) | 控件首次创建完成时 |
| `SpfOnStateSync` | `StateCsv` (String), `Count` (Integer) | 面板打开 / F10 重载时，每行格式 `$var=value` |
| `SpfOnParamChanged` | `VarName` (String), `Value` (Float) | 任意来源（本面板 / `INS` / 快捷键 / 同步通道）改值时 |
| `SpfOnEntityCountsChanged` | `WorldCount`, `NpcCount`, `CutsceneCount`, `UiCount` (Integer) | 当前场景实装角色数量变化时 |
| `SpfOnThemeChanged` | `bLightMode` (Boolean), `UiScale` (Float) | 玩家切换浅色/深色主题或 UI 缩放时 |

#### 蓝图连线示例（视觉高亮与文字刷新）
```text
[Custom Event: SpfOnParamChanged]
  ├─ VarName (String)
  └─ Value   (Float)
        │
        ▼
  [Switch on String (VarName)]
   ├─ "$group_dress" ──▶ 按 Value==1 切换按钮 BackgroundColor 高亮色 / 播放 UMG 动效
   └─ "$sheer"       ──▶ BarSheer.SetValue(Value) ──▶ NumSheer.SetText(Format("{0}%", Round(Value*100)))
```

> **重要**：在 `SpfOnParamChanged` 里调用 `BarSheer.SetValue(Value)` 时，UE `USlider::SetValue` 不会递归触发 `OnValueChanged`；若你在自定义控件中存在回环风险，加一个 `bSyncingFromSpf` 布尔保护即可。
