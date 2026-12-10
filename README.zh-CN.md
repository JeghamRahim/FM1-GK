# M-VAVE FM-1 的 Groove Keystone 固件

[English](README.md) · 简体中文

Groove Keystone（GK）把 M-VAVE FM-1 变成一台鼓与贝斯律动机，播放 Groove Keystone 网页应用的歌曲。本固件基于 M-VAVE 的开源固件
（[m-vave/fm1_open](https://github.com/m-vave/fm1_open)，V14）：按键、旋钮、屏幕、MIDI、Flash 和音频输出来自官方代码，音频引擎、
音序器和页面则是 GK 自己的。FM-1 原有的乐器（DX7 音色库、8 条轨道、官方页面）不包含在本固件中。

- **鼓：** 标准排列的 8 个声音（底鼓、军鼓、闭镲、开镲、落地通鼓、高通鼓、吊镲、叮叮镲），采样或 808 / 909 合成。
- **贝斯：** 网页应用的 22 个 Disco 引擎预设（Disco 文件的 8 个、8 个 GM 贝斯、6 种拨弦电贝斯）及 SD 卡的采样贝斯，带包络、共振滤波器、LFO 和琶音器。
- **音序器：** 2 个场景 × 12 个槽位，16 个白键演奏；步进网格、钢琴卷帘、三连音、摇摆、实时录音。

完整说明（英文）见 [docs/GK-FIRMWARE.md](docs/GK-FIRMWARE.md)，现成的固件在 [release/](release/README.md)。刷写前请先备份；
M-VAVE 的 Workbench 随时可以恢复原厂 V15 固件。

许可：应用代码为 [GPLv3（附 FM1 SDK 链接例外）](LICENSE.md)，设备 SDK 以二进制形式提供，另有条款；分发时请保留
[SDK 条款、第三方许可和贡献者声明](THIRD_PARTY.md)。
