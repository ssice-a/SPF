# SPF 角色蓝图模板 · UE 5.4

工程内包含已编译的编辑器资产和可选的生成工具。只做资源编辑时，可以直接将 Content/SPF/Examples 目录复制到空白 UE 5.4 工程的 Content/SPF/ 下，保留目录结构。也可以在安装了 VS 2022 C++ 工具链的机器上打开 SpfAuthor.uproject。两份资产使用引擎自带的 TutorialTPP_Skeleton。工程只引用这份骨架，未重新分发引擎资产。

## 先验证姿态

1. 打开 ABP_SPF_Hand_Post 的 AnimGraph。输入姿态经过坐标空间转换、Two Bone IK、Spring Controller 后送回输出。所有权重默认归零，便于先看原姿态。
2. 在预览实例中把 SpfHandWeight 调到 1，给 SpfHandOffset 一个小偏移，例如 (3, 0, 0)。确认右手运动方向和肘弯位置。SpfSpringWeight 控制附加的骨骼弹簧，建议从 0.15 试起。弹簧节点最大位移为 2 cm。
3. ABP_SPF_Slot_Example 演示将输入姿态接入 UpperBody 插槽。在角色主动画图中复用插槽并接到最终输出。需要只影响上半身时，使用 Layered Blend per Bone 指定实际脊柱骨作为分层起点。插槽名称本身不会限制作用骨骼。
4. 同骨架的 AnimSequence 或 Montage 由作者提供。动态 Montage 需要可达的插槽，已有 Montage 遵循资源内的插槽配置。模板没有挥手动画文件。

## 适配自己的角色

作者可以把节点复制到已有的角色动画图，合并原后处理，也可以把自己有权使用的编辑器骨架迁入本工程后生成一份新蓝图。先关闭这个模板工程的编辑器，从本目录运行 PowerShell。默认只校验示例。

```powershell
.\Verify.ps1 -Engine 'C:\Program Files\Epic Games\UE_5.4'
.\Verify.ps1 -Engine 'C:\Program Files\Epic Games\UE_5.4' -Create -Skeleton '/Game/MyHero/SK_Hero_Skeleton.SK_Hero_Skeleton' -Folder '/Game/MyHero/SPF' -Hand hand_r -Elbow lowerarm_r -SpringBone hand_r
```

生成器会拒绝覆盖同名资产。目录、骨名按角色实际情况填写。手腕和肘关节要属于正确的两段骨链，示例中肘部引导点是前臂局部偏移 (0, -12, 0)。换骨架后先检查弯曲方向。SpfHandOffset 使用手骨局部空间，SPF 输出由屏幕水平和垂直位移计算。需要镜头相对的拖动时，应在自己的动画图中完成坐标转换。

## 接入游戏

- 将随包的 Hand_Interaction/mod.ini 合并到角色已有的声明中，改成真实网格和动画路径。无需同时创建两个命中同一网格的角色包。
- 在主动画图或已有后处理里保留 Float 类型的 SpfHandWeight、SpfSpringWeight，Vector 类型的 SpfHandOffset。若目标游戏没有暴露动态后处理接口，优先在作者的骨骼网格中指定兼容的 Post Process Anim Blueprint，或直接合入已有图。
- 将适配后的蓝图与动画按目标项目方式烹制和打包。编辑器工程和原始 uasset 留在制作端。示例 INI 不会自动安装或覆盖游戏里的后处理。
- 在世界里按 Ctrl+F7 检查挥手，光标可见时按住左键拖动右手。分别检查同模 NPC、松手、拖动中切图、F10 重载、F11 暂停、进入剧情和返回世界。默认交互排除剧情和 UI。
