阵亡处增援 · HellForge C 实验版

移植自 ReinforceWhereYouFell v14 experimental。记录本机玩家最后有效的存活坐标，在队友呼叫增援并进入等待队列后尝试校正队列的 X/Y。首轮空投不参与修改。仅处理经本机所有权和版本检查通过的 0 号队列槽；其他队列槽跳过。
队列坐标回读通过和实际落地是两个不同的验证点。最终落点及房主/客机差异待进游戏验证。
在启动器的 CLIENT ONLY 分组启用。朋友无需安装。仍须队友发起正常的增援。
在暂停菜单的 MODS → 阵亡处增援里可以开启或关闭落点校正，默认开启。此菜单需要 Bingus Shared Loader 和 Mod Options Menu。

环境：Windows x64，HellForge SDK 20，游戏构建 25480438。
导入：在 HellForge 的 Mods 页面选择 Add mods，打开此 ZIP，然后启用。测试时请停用对应的原 Lua 版本，以免同一功能叠加。
此包自带预编译 DLL 和 C 源码。游戏加载时会核对两个游戏文件的 SHA-256。
验证范围：Windows x64 编译、离线逻辑测试和包结构检查。游戏内与联机实测待进行。
