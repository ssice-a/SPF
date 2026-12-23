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

- **实时滑块、形态键与调色**  
  如果 Mod 提供了形态键、颜色、透明度或其它可调参数，可以直接在面板里拖动滑块实时看到变化。设置里也提供「镜头拉近防虚化」开关，近距离看角色时不会被半透明抖动遮挡。

- **物理、配件、动作与 3D 交互**  
  支持 Mod 附带的物理蓝图、配件/特效挂载、溶解过渡与自定义动作；支持在游戏里直接用鼠标点击或拖拽指定部位进行实时互动。进入过场剧情时会自动避让，不干扰正常演出。

- **普通纯 Pak Mod 也能用（在线材质编辑）**  
  就算你装的是没有写 `mod.ini` 的普通 Pak 角色 Mod，也可以在面板里直接展开它的材质槽，实时开关某个部位的显隐、调半透明或修改材质参数，调满意后还能存成自己的配置，不需要改原包。

- **独立控制面板与热重载**  
  自带中/英文控制面板，独立悬浮显示，不改游戏本身的画面设置。调整 `spf.ini` 或 `mod.ini` 后不需要重启游戏，按快捷键就能热重载；需要对比原版外观或正常游玩时，也可以一键暂停全部效果。

## 怎么安装与使用

推荐使用 **极光加载器（[Aurora](https://github.com/Daturaxoxo/Aurora) · [官网](https://getaurora.moe)）** 来加载 SPF 与《白银之城》Mod。极光原生支持 `.pak` 模组与 `.asi` 插件注入，也与 SPF 的目录自动探测、`F10` 热重载联动以及持久化目录设计直接匹配。

### 方式一：通过极光加载器安装（推荐）

1. **安装极光加载器**  
   前往 [Aurora GitHub 仓库](https://github.com/Daturaxoxo/Aurora)（或 [getaurora.moe](https://getaurora.moe)）下载安装极光加载器，首次打开按提示配置好《白银之城》游戏目录。

2. **导入 `SPF.asi` 插件**  
   获取编译好的 `SPF.asi`（从本仓库 Releases 下载，或本地运行 `build.bat` 在 `bin/SPF.asi` 生成），在极光加载器中作为注入插件（`.asi` / `SPF_Aurora_Plugin.zip`）导入并启用。  
   > 如果你是从源码自行编译，可以直接运行仓库自带的部署脚本，自动把 `SPF.asi`、配置和 29 个内置图标同步到极光与游戏目录：
   > ```powershell
   > powershell -ExecutionPolicy Bypass -File tools\deploy_aurora.ps1 -AuroraModsDir "<游戏根目录>\SilverPalace\Content\Paks\AuroraMods"
   > ```

3. **配置与图标目录（`_SPF` 持久化）**  
   极光在退出游戏时会清理 `Binaries\Win64\Everlight\`，因此 SPF 会自动把配置、状态、图标和日志存放在游戏 Mod 目录下的 `_SPF/` 文件夹中，避免配置丢失：
   ```text
   <游戏根目录>/SilverPalace/Content/Paks/AuroraMods/
   ├── _SPF/
   │   ├── spf.ini                    # 来自 config/spf.ini（全局设置与快捷键）
   │   ├── game_profile.ini           # 来自 config/game_profile.ini（角色名与默认材质路径）
   │   ├── ue54_offsets.ini           # 来自 config/ue54_offsets.ini（可选偏移配置）
   │   ├── assets/icons/builtin/      # 来自 assets/icons/builtin/*.dds（29 个面板分类图标）
   │   └── logic/                     # 可选：放入全局逻辑包（如 examples/SPF_Global_MaterialOverride）
   └── <你的角色 Mod 文件夹>/          # 由极光管理的 .pak/.utoc 与对应 mod.ini
   ```
   > 即使不手动复制配置文件，只导入 `SPF.asi` 也能正常启动并自动创建 `_SPF/`；补齐 `config/` 与 `assets/icons/builtin/` 可获得完整中文角色名映射与面板图标。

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

## 给 Mod 作者

制作支持 SPF 的 Mod 时，网格、贴图、材质、物理蓝图和动画仍按标准 UE 5.4 方式打包，只需要在 Mod 目录放一份文本格式的 `mod.ini` 来声明按键组、形态键滑块、材质参数、交互区域或自定义界面即可。

仓库里提供了完整说明和可直接参考的配置示例：

- 配置示例目录：[examples/](examples/)
- 架构与 `mod.ini` 语法说明：[docs/architecture-and-spec.md](docs/architecture-and-spec.md)
- 资源与调度实用指南：[docs/resource-scheduling-guide.md](docs/resource-scheduling-guide.md)
- 自定义 UMG 界面接入指南：[docs/umg-author-guide.md](docs/umg-author-guide.md) · [docs/Author_Custom_UI_SDK.md](docs/Author_Custom_UI_SDK.md)

## 从源码编译

需要 Windows 10/11 (x64) 和 Visual Studio 2022（带 C++ 桌面开发工具链），在仓库根目录直接运行：

```bat
build.bat
```

编译完成后会在 `bin/` 下生成 `SPF.asi` 以及 `mod.ini` 校验工具 `spf_validate.exe`。

## 许可

本项目基于 [MIT License](LICENSE) 开源。仓库不包含任何游戏本体资源，相关游戏资产版权归原版权方所有。
