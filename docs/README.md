# 文档索引 / Docs Index

本目录只保留**当前有效**的参考文档：使用说明、部署手册、架构与硬件事实、文件格式、
Web/API 契约和贡献流程。

**文档规则**

- 开发计划、任务记录、UI 走查等中间过程文档在完成后删除，需要追溯时查
  `git log -- docs/`（历史版本仍在 git 中）。
- 硬件、引脚、分区、版本号只以代码 / 板卡定义 / 真机读取为准；文档与代码冲突时
  先改文档，再改代码。
- 新增文档前先确认没有同类文档；不要为一次性任务新建 `docs/tasks/` 目录。

## 使用

- [用户指南](../USER_GUIDE.md) — 硬件按键、主页、阅读、设置、AI 与多媒体
- [Web 服务器使用](webserver.md) — 传输模式、四个页面、设置面板与安全说明
- [Web 服务器端点](webserver-endpoints.md) — HTTP / WebSocket / WebDAV / UDP
- [SD 卡字体](sd-card-fonts.md) — 安装、转换与 Unicode 区间
- [故障排查](troubleshooting.md) — 网络、上传、语音中继与 mDNS
- [翻页性能基线](reading-page-turn-baseline.md) — 测量方法与历史数据

## 部署

- [VoiceRelay 服务器搭建与协议](../relay/README.md) — 接口、Provider、设备管理
- [VoiceRelay 部署手册](../relay/DEPLOY.md) — Ubuntu / Windows 安装、升级、回滚、
  备份与排障
- [固件安装](../README.md#安装固件) — Releases 合并镜像、Winbond / Puya flash、
  USB 与 esptool 参数
- [发布流程](contributing/development-workflow.md#release) — 版本号、标签与
  GitHub Actions 构建发布固件

## 架构与硬件

- [硬件与构建事实](hardware.md) — SoC / flash / PSRAM、完整引脚表、分区表、
  工具链、真机验证清单与已知边界
- [Activity 管理器](activity-manager.md) — 页面栈、生命周期与内存所有权
- [文件格式](file-formats.md) — `book.bin` v8、`section.bin` v28、阅读记录 /
  计划 / 生字词 / 词典缓存
- [AI 原生 V1 接口契约](ai-native/api-v1.md) — `passage_id`、`/reader/query`、
  `/sync` 与 outbox
- [断字 trie 格式](hyphenation-trie-format.md)
- [i18n](i18n.md) — 翻译文件、生成流程与 CJK 字体覆盖
- [专注阅读](focus-reading.md) — 视觉注视点排版

## 贡献

- [贡献者文档](contributing/README.md) — 环境、架构、工作流、测试与调试
- [翻译指南](translators.md)
- [项目范围](../SCOPE.md) / [治理](../GOVERNANCE.md)

## 参考

- [生字词功能说明](Reading_Companion_百词斩功能.md) — 七键交互、学习与复习模型
 （代码注释引用的数据结构来源）
- [与 XTOS 的界面对比](comparison.md) — 上游 CrossPoint 0.5.1 对比
- [images/](images)、[screenshots/](screenshots)、[boot_sound/](boot_sound) —
  文档配图、真机截图与开机音效素材
