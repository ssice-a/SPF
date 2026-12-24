# SPF (Silver Palace Framework)

面向《白银之城》的 Mod 运行时控制插件，用来在游戏内管理外观切换、实时调参、材质编辑、物理与 3D 交互。

## 为什么需要这个插件

在 UE5 游戏里，常规的 Pak Mod 只能做静态的模型或贴图替换，装进去是什么样，游戏里就一直是什么样。想按快捷键拆一件外套、拖滑块调体型或发色、用鼠标拖拽触发部位交互，或者微调一下材质效果，单靠替换 Pak 包本身是做不到的；就算靠改蓝图硬塞逻辑，不同 Mod 之间也容易互相覆盖、切场景失效，改一点东西就得重启游戏。

SPF 做的事情就是把「美术资源」和「游戏内控制」拆开：

- 模型、贴图、材质、物理和动画依然走游戏原本的 Pak 加载，不改游戏自带的加载方式；
- 按键切换、滑块参数、形态键、材质覆写、3D 交互、控制面板和配置热重载统一交给 SPF 在游戏运行时处理。

对玩家来说，装上插件就能直接用上带换装和交互功能的 Mod，也能顺手管理普通 Pak Mod；对作者来说，不用给每个角色重复写一套按键、UI 和防冲突逻辑，配一份 `mod.ini` 就能直接接入。如果你之前用过 [EFF](https://github.com/ssice-a/EFF)，整体用法会比较眼熟。

## 能做什么

- **快捷键换装与部位显隐**  
  支持按作者设定的按键或在面板里直接开关服装部件、切换组合预设。当前选中的状态会自动保存，下次进游戏不用重新调，角色在大世界和界面展示里也会同步生效。

- **实时滑块、形态键、防虚化与隐藏 UID**  
  如果 Mod 提供了形态键、颜色、透明度或其它可调参数，可以直接在面板里拖动滑块实时看到变化。内置**镜头与近距防虚化**与**隐藏界面 UID 水印**（左下角常驻/资料页/拍照分享，保留延迟显示且 F11 暂停时仍保护隐私），两者默认开启，可在设置页随时开关无损还原。

- **物理、配件、Niagara 特效与 3D 交互**  
  支持 Mod 附带的物理蓝图、骨骼/静态网格挂件、Niagara 粒子特效（含纯蓝图 `niagara.ground_trace` 真实地面/台阶/高台边缘射线感知与官方模板材质/曲线覆写）以及自定义动作；支持在游戏里直接用鼠标点击或拖拽指定部位进行实时互动。进入过场剧情时会自动避让，不干扰正常演出。

- **普通纯 Pak Mod 也能用（在线材质编辑）**  
  就算你装的是没有写 `mod.ini` 的普通 Pak 角色 Mod，也可以在面板里直接展开它的材质槽，实时开关某个部位的显隐、调半透明或修改材质参数，调满意后还能存成自己的配置，不需要改原包。

- **独立控制面板与热重载**  
  自带中/英文控制面板，独立悬浮显示，不改游戏本身的画面设置。调整 `spf.ini` 或 `mod.ini` 后不需要重启游戏，按快捷键就能热重载；需要对比原版外观或正常游玩时，也可以一键暂停全部效果。

## 怎么安装与使用

推荐使用 **极光加载器（[Aurora](https://github.com/Daturaxoxo/Aurora) · [官网](https://getaurora.moe)）** 来加载 SPF 与《白银之城》Mod。极光原生支持 `.pak` 模组与 `.asi` 插件注入，也与 SPF 的目录自动探测、`F10` 热重载联动以及持久化目录设计直接匹配。

### 方式一：通过极光加载器安装（推荐）

1. **安装极光加载器**  
   前往 [Aurora GitHub 仓库](https://github.com/Daturaxoxo/Aurora)（或 [getaurora.moe](https://getaurora.moe)）下载安装极光加载器，首次打开按提示配置好《白银之城》游戏目录。

2. **在极光加载器中安装 `SPF.asi` 插件（GUI 操作步骤）**  
   1. 前往本仓库 [Releases](https://github.com/ssice-a/SPF/releases) 下载 **`SPF_Aurora_Plugin.zip`**（或 `SPF.asi`；本地编译产物固定在 `bin/SPF.asi`）。
   2. 打开极光加载器，切换到《白银之城》**主页面**。
   3. 点击主页面**左下角的菜单按钮**。
   4. 在弹出的菜单中点击 **「加入第三方脚本」**。
   5. 在文件选择框中选中刚下载的 **`SPF_Aurora_Plugin.zip`**（或解压后的 `SPF.asi`）完成导入并确认已启用。
   6. （推荐可选）下载同版本的 **`SPF_Data_Pack.zip`**，手动解压到 `<游戏根目录>/SilverPalace/Content/Paks/AuroraMods/`，确认生成 `_SPF/` 文件夹（内含 29 个内置分类图标、外置配置模板及默认关闭的全局材质覆写包；不装也能正常运行，仅少图标与全局材质预设）。
   > 升级新版本时，只需重复上述「左下角菜单 → 加入第三方脚本」重新导入新版 `SPF_Aurora_Plugin.zip` 即可，你的个人配置 `spf.ini`、`state.ini` 与 `game_profile.user.ini` 会保存在 `_SPF/` 中不受影响。
   >
   > 如果你是从源码自行编译，可以直接运行仓库自带的部署脚本（会自动探测极光 Mod 目录，也可手动传入 `-AuroraModsDir`），自动打包 `SPF_Aurora_Plugin.zip` / `SPF_Data_Pack.zip` 并同步 `SPF.asi`、配置和 29 个内置图标；升级版本时会自动更新带版本号的 `game_profile.ini`，同时完整保留你的 `spf.ini` 和 `game_profile.user.ini`：
   > ```powershell
   > powershell -ExecutionPolicy Bypass -File tools\deploy_aurora.ps1
   > ```

3. **配置与图标目录（`_SPF` 持久化）**  
   极光在退出游戏时会清理 `Binaries\Win64\Everlight\`，因此 SPF 会自动把配置、状态、图标和日志存放在游戏 Mod 目录下的 `_SPF/` 文件夹中，避免配置丢失：
   ```text
   <游戏根目录>/SilverPalace/Content/Paks/AuroraMods/
   ├── _SPF/
   │   ├── spf.ini                    # 来自 config/spf.ini（全局设置与快捷键，升级时保留）
   │   ├── game_profile.ini           # 来自 config/game_profile.ini（游戏默认材质路径与防虚化规则，随版本自动更新）
   │   ├── game_profile.user.ini      # 可选：用户自定义覆盖 / 别名 / 增量防虚化规则（永不覆盖，支持 F10 热重载）
   │   ├── ue54_offsets.ini           # 来自 config/ue54_offsets.ini（可选特征码与偏移配置）
   │   ├── assets/icons/builtin/      # 来自 assets/icons/builtin/*.dds（29 个面板分类图标）
   │   └── logic/                     # 可选：放入全局逻辑包（如 examples/SPF_Global_MaterialOverride）
   └── <你的角色 Mod 文件夹>/          # 由极光管理的 .pak/.utoc 与对应 mod.ini
   ```
   > 即使不手动复制配置文件，只导入 `SPF.asi` 也能正常启动并自动创建 `_SPF/`；补齐 `config/` 与 `assets/icons/builtin/` 可获得完整面板图标与可热修的游戏适配配置。角色名称直接从 UE 资产路径和 `mod.ini` 动态解析，不再维护会随游戏更新过时的离线角色字典。

4. **导入 Mod 并启动游戏**  
   像平常一样在极光里导入并启用角色 Mod（支持带 `mod.ini` 的 SPF Mod，也支持普通纯 Pak Mod），通过极光启动游戏。进游戏后按 `Insert` 打开 SPF 控制面板即可开始切换和调参。

### 方式二：其他 ASI 加载器（便携模式）

如果你使用的是其他 ASI 加载方式，将 `SPF.asi` 放入加载器的插件目录，并在同级新建 `SPF/` 文件夹，放入 `config/` 下的配置文件（`spf.ini`、`game_profile.ini`、`ue54_offsets.ini`）与 `assets/` 图标目录即可。

### 常用快捷键

快捷键可以在面板设置页或 `spf.ini` 里按自己的习惯修改：

| 默认按键 | 作用 |
| :--- | :--- |
| `Insert` | 打开 / 关闭控制面板 |
| `Ctrl + Insert` | 强制呼出默认独立面板（使用第三方自定义界面皮肤遇到问题时可用于切回） |
| `F10` | 热重载 `spf.ini` 与所有 `mod.ini` 配置 |
| `F11` | 临时暂停 / 恢复全部 Mod 覆写效果 |

## 抗游戏版本更新设计

- **不写死会随版本变化的内容**：角色名直接从运行时 UE 资产路径提取，不内置离线角色名表；材质路径、消融母材质、镜头防虚化系统/字段/CVar/MPC 以及隐藏 UID 控件规则全部外置到版本化的 `game_profile.ini`（并支持 `game_profile.user.ini` 无损叠加与热重载）。
- **运行时自校准与自诊断**：核心符号（`GObjects`、`FName::AppendString`、`ProcessEvent` 等）通过 AOB 特征码自动定位，`UStruct` / `FField` / `USkeletalMeshComponent` 字段偏移与 VTable 槽位启动时动态校准；面板设置页支持一键导出 `_SPF/diagnostics_dump.txt`，直接查看当前校准偏移与游戏系统清单，游戏更新改名字段时改 INI 按 `F10` 即可修复，无需重编 DLL。

## 给 Mod 作者

制作支持 SPF 的 Mod 时，网格、贴图、材质、物理蓝图和动画仍按标准 UE 5.4 方式打包，只需要在 Mod 目录放一份文本格式的 `mod.ini` 来声明按键组、形态键滑块、材质参数、交互区域或自定义界面即可。

仓库里提供了完整说明和可直接参考的配置示例：

- 配置示例目录：[examples/](examples/)
- 架构与 `mod.ini` 语法说明：[docs/architecture-and-spec.md](docs/architecture-and-spec.md)
- 资源与调度实用指南：[docs/resource-scheduling-guide.md](docs/resource-scheduling-guide.md)
- 自定义 UMG 界面接入指南：[docs/umg-author-guide.md](docs/umg-author-guide.md)

### 配套制作工具仓库（🚧 开发中，尚未完善）

为进一步简化角色 Mod 的资产整理、`mod.ini` 生成、蓝图与粒子/交互对接，以下配套工具插件已单独建仓推进（目前均处于早期搭建阶段，暂未完工）：

- **Blender 插件**：[ssice-a/SPF-blender](https://github.com/ssice-a/SPF-blender) — Blender 4.2+ 辅助插件（材质槽/形态键检视、`mod.ini` 生成、3D 交互区域可视化标注等，开发中）
- **UE 5.4 插件**：[ssice-a/SPF-ue](https://github.com/ssice-a/SPF-ue) — UE 5.4 编辑器插件 `SpfToolkit`（`BFL_SpfApi`、物理/交互 AnimVar、Niagara 地面射线参数与 UMG 模板辅助等，开发中）

## 从源码编译与目录约定

需要 Windows 10/11 (x64) 和 Visual Studio 2022（带 C++ 桌面开发工具链），在仓库根目录直接运行：

```bat
build.bat
```

### 生产 DLL 与固定目录说明

| 路径 | 说明 |
| :--- | :--- |
| **`bin/SPF.asi`** | **生产插件 DLL/ASI 固定输出路径**（纯代码、零内嵌资源、零 DX12/DXGI 导入、静态 CRT） |
| `bin/tools/` | 本地辅助工具（`spf_validate.exe`、`spf_convert.exe`、`spf_ui_preview.exe`） |
| `build/` | 编译中间文件（`obj/`、`imgui/`）、本地调试符号（`symbols/SPF.pdb`）与自动化测试程序（`tests/`） |
| `dist/` | 发布打包产物（由 `tools\deploy_aurora.ps1` 从 `bin/SPF.asi` 生成 `SPF.asi`、`SPF_Aurora_Plugin.zip`、`SPF_Data_Pack.zip`） |
| `src/` | 核心 C++17 源码（按 `core/`、`ue/`、`ui/`、`assets/`、`entry/` 分层） |
| `config/` | 默认外置配置模板（`spf.ini`、`game_profile.ini`、`ue54_offsets.ini`） |
| `assets/icons/builtin/` | 29 个外置预烘焙 `.dds` 面板图标 |
| `examples/` | 官方 `mod.ini` 配置示例与默认逻辑包 |
| `tools/` | 工具源码（`cli/`）、辅助脚本（`scripts/`）、部署脚本（`deploy_aurora.ps1`）与 UE 5.4 作者模板工程（`ue_author/`） |
| `tests/` / `docs/` | 自动化测试源码与开发/架构文档 |

## 许可

本项目基于 [MIT License](LICENSE) 开源。仓库不包含任何游戏本体资源，相关游戏资产版权归乐元素（Happy Elements / Silver Studio / Elementa）及相关版权方所有。

## 用户协议与免责声明

<details>
<summary>在下载、安装或使用 SPF 之前，请仔细阅读本协议。使用 SPF 即代表你已阅读、理解并同意以下条款。</summary>

### 1. 开源许可与最终用户权利

- SPF 基于 **MIT** 许可证开源。用户可以在遵守该许可证的前提下使用、修改和分发源代码。
- 最终用户可以在不修改 SPF 的前提下使用和分发软件本体。

### 2. 反欺诈声明

- 不得在网络销售平台单独售卖 SPF 软件本体而不提供本仓库地址和必要的售后服务。
- SPF 在 GitHub 免费开源。如果通过付费购买获得软件本体，请知悉它可以从 GitHub 免费获取。

### 3. 内容合规与行为约束

- SPF 不包含任何游戏美术资产。《白银之城》（Silver Palace）的官方动画、场景、模型和其他游戏资产归乐元素（Happy Elements / Silver Studio / Elementa）及相关版权方所有，不适用 MIT 许可证。
- 不得利用 SPF 或游戏官方资产制作、播放或传播违反法律法规、违反游戏规则或引起社区不适的内容。

### 4. 风险与免责声明

- SPF 仅供学习、技术研究和交流使用。使用本工具可能违反游戏服务条款并产生账号封禁、数据损坏或其他风险。
- 因使用 SPF 造成的直接或间接损失由使用者自行承担，项目不承担法律或经济责任。建议使用测试账号进行验证。

</details>
