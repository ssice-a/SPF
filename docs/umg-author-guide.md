# SPF 自定义 UMG 资产与调度器开发指南

`SPF.asi` 是纯粹的 **UE 5.4 调度器 / 宿主 / 数据总线**，不绑死任何特定界面样式。作者可以自由在 UE 5.4 编辑器里制作任意 **UMG 资产（`UUserWidget`）**，通过 `mod.ini` 的 `[UIWidget*]` 交给 SPF 统一加载、跨关挂载、输入仲裁与状态同步。

---

## 1. 四种挂载模式（`[UIWidget*]` `mode=`）

| `mode=` | 挂载位置与生命周期 | 典型用途 |
| :--- | :--- | :--- |
| **`shell`** | `UGameViewportClient::AddViewportWidgetContent(ZOrder=99999)`（跨 `OpenLevel` 永不销毁，无视主 UI 隐藏与 `Image_DisableInput`） | 整套主面板外壳 / UI 换肤包（如默认 `SPF_Shell_ModHub` 或社区自定义宫廷/极简皮肤）。支持 `spf.ini` `[UI] active_shell=` 切换或按 `priority` 仲裁 |
| **`tab_content`** | 自动实例化并**嵌入当前激活 Shell 的右侧内容槽** | 单个角色 Mod 的专属定制页面（带立绘、动画特效、特殊布局）。未声明 `tab_content` 的普通 Mod 自动走 Shell 的标准行模板渲染 |
| **`overlay`** | 独立挂在 `UGameViewportClient` 指定 `z_order` 层 | 快捷换装轮盘、独立 HUD、实时动作按钮条。支持 `key=`/`modifier=` 热键开关与 `visible=<expr>` 条件显隐 |
| **`world_space`** | 挂载到目标角色骨骼的 3D `UWidgetComponent`（`mount_bone=` + `offset=`） | 跟随角色 3D 空间的提示牌或交互标点 |

### 输入与鼠标焦点仲裁（`input=`）
SPF 在所有当前可见的 Shell 与 Overlay 之间自动取最高优先级：`modal > cursor > passthrough > none`：
- `none`：纯展示（`HitTestInvisible`），完全不拦截键鼠；
- `passthrough`：悬停控件时响应点击，空白处透传给游戏；
- `cursor`：显示光标，点击命中控件消费，不锁死其他普通热键；
- `modal`：完整面板模式（`F8` 开关、`ESC` 关闭，抑制角色游玩热键防误触）。

---

## 2. 两种零 C++ 双向通信方式（可自由混用）

### 方式 A：零蓝图自动接线（`bind.<控件名>=<命令|$变量>`）
纯美术/界面设计师无需连任何蓝图节点，只需在 UMG Designer 里给 `UButton` / `USlider` / `UCheckBox` 起好名字并在 `mod.ini` 里声明：

```ini
[UIWidgetAlfPage]
widget=/Game/ModContent/Alf/UI/WBP_AlfCustomPage.WBP_AlfCustomPage_C
mode=tab_content
bind.Btn_Coat=cycle outer           ; 点击循环切换 outer 分组
bind.Btn_Light=set_group outer 2    ; 点击直达 outer 状态 2
bind.Btn_Glow=set $glow 1.0         ; 点击将 $glow 设为 1.0
bind.Slider_Bust=$morph_bust        ; 滑块/复选框与 $morph_bust 双向自动同步
bind.Btn_Combo=call ActionDressUp   ; 点击执行 [ActionDressUp]
bind.Btn_Dance=play Transform       ; 点击播放 UE 原生动画 [AnimationTransform]
bind.Btn_Stop=stop Transform        ; 点击停止动画
bind.Btn_Reset=reset                ; 点击重置本 Mod 参数
```

### 方式 B：纯蓝图接口 `BFL_SpfApi` + `SpfOn*` 推送事件（高级作者）
使用 `tools/ue_generate_spf_api_bp.py` 在 UE 5.4 编辑器生成纯蓝图函数库 `/Game/SPF/Core/BFL_SpfApi`（**零 C++ 插件依赖**，不装 SPF 调用也是安全空操作；安装 SPF 后 `SPF.asi` 通过 `ProcessEvent` 实时截获并事务提交）：

#### UMG -> SPF（调用 `BFL_SpfApi` 静态函数）
| 函数名 | 参数 | 作用 |
| :--- | :--- | :--- |
| `SpfSetParam` | `(FString ModId, FString VarName, float Value)` | 事务修改任意 `$var` 并自动广播 `sync` 通道 |
| `SpfCycleGroup` | `(FString ModId, FString GroupId)` | 循环切换指定 ToggleGroup |
| `SpfSetGroupState` | `(FString ModId, FString GroupId, int32 StateIndex)` | 直达指定状态 |
| `SpfRunAction` | `(FString ModId, FString ActionId)` | 执行编译型 `[Action*]` |
| `SpfPlayAnim` / `SpfStopAnim` | `(FString ModId, FString AnimId)` | 播放/停止 UE 原生动画 |
| `SpfResetMod` | `(FString ModId)` | 重置 Mod 到默认状态 |
| `SpfSelectMod` | `(FString ModId)` | 切换主 Shell 当前选中的 Mod 标签 |
| `SpfSetPanelOpen` | `(bool bOpen)` | 打开/关闭主 Shell |
| `SpfToggleOverlay` | `(FString ModId, FString WidgetId)` | 开关指定 `mode=overlay` 浮窗 |
| `SpfSendCommand` | `(FString CommandLine)` | 通用指令逃生口（如 `"set Alf_Deluxe $group_outer 2"`、`"close"`） |

#### SPF -> UMG（作者 UMG 按需声明同名自定义事件即可自动收到推送）
| 事件名 | 参数 | 触发时机 |
| :--- | :--- | :--- |
| `SpfOnInit` | `(FString ModId)` | 控件首次被 SPF 实例化并挂载后 |
| `SpfOnParamChanged` | `(FString VarName, float Value)` | 本 Mod 或同 `sync` 通道任意参数变更时 |
| `SpfOnStateSync` | `(TArray<FString> VarNames, TArray<float> Values)` | 首次挂载、面板打开及 `F10` 热重载后全量同步 |
| `SpfOnEntityCountsChanged` | `(int32 World, int32 Npc, int32 Cutscene, int32 Ui)` | 场景在场实体数变化时 |
| `SpfOnShellThemeChanged` | `(bool bLightMode, float UiScale)` | 主 Shell 切换亮/暗主题或缩放比例时 |

#### 整套外壳皮肤契约（仅 `mode=shell` 作者需要实现）
| 事件名 | 参数 | 作用 |
| :--- | :--- | :--- |
| `SpfShellSetVisible` | `(bool bVisible)` | 显示/隐藏主外壳（可接 UMG 淡入淡出动画） |
| `SpfShellRefreshMods` | `(TArray<FString> ModIds, TArray<FString> Names, TArray<bool> InScene, FString SelectedId)` | 刷新左侧 Mod 列表与在场绿点 |
| `SpfShellMountTabContent` | `(FString ModId, UUserWidget* CustomWidget)` | 若 `CustomWidget != nullptr` 则嵌入作者专属 UMG 页面；为 `nullptr` 则展示标准模板容器 |
| `SpfShellSyncStandardModView` | `(FString JsonOrStructSnapshot)` | 填充普通 `mod.ini` Mod 的卡片/开关/胶囊/滑块/动作行 |
