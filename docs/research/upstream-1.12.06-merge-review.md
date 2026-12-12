# 上游 1.12.06 合并评估（2026-12-12）

## 判断

建议分功能吸收，以 `v1.12.06`（`b0fe4e2`）为应用代码基线。优先采用差异重扫和内容索引稳定性修复，其次适配内容搜索与设置界面。当前 Fork 保留磁盘索引、批量文件操作和 Finder 标签定制，不宜覆盖整个文件。

上游主线最新 `9b10369` 比发布标签多一次产品网站截图更新；该提交不影响应用功能，本次不需要同步产品网站。

## 实际差异与预演

- 共同祖先：`968b643`；上游在此之后将本轮功能集中在 `b0fe4e2`。
- 上游相对共同祖先改动 71 个文件；已提交 Fork 改动 66 个，其中 30 个重叠。
- `git merge-tree --write-tree` 只作预演，不修改当前工作树。对第三阶段提交 `1114774` 的预演有 **15 个文本冲突文件**。
- 本轮有界扫描改动还与上游 7 个核心文件重叠：`DirectoryScanner.cpp/.h`、`SearchEngine.cpp/.h`、`ServiceEngine.cpp/.h`、`ServiceEngine+FSEvents.cpp`。这些额外改动未计入上述 15 个冲突。

冲突涉及：`ContentView.swift`、`MacEverythingApp.swift`、`ResultRow.swift`、`MacSearchBridge.mm`、`ServiceEngine+Content.cpp`、`ServiceEngine+FSEvents.cpp`、`Info.plist`、中英文本地化、Makefile、两份 README、变更日志目录、版本校验脚本和测试。

## 建议吸收的功能

| 优先级 | 上游功能 | 对当前 Fork 的价值 | 合并方式与约束 |
|---|---|---|---|
| P0 | `reconcileSubtree` 差异重扫 | 未变化文件保留 ID、倒排表和 WAL；直接减少重扫分配、墓碑、压缩和内容重建 | 手动移植比较与保留 ID 的逻辑；新鲜路径表、旧记录查找和扫描结果继续使用磁盘存储。当前内存优化已按此方向实现磁盘差异重扫；无变化重扫保留记录 ID，真实两次大型重扫后的短期后台占用已回到 80 MB 内 |
| P1 | SMB/NAS 未变化内容不重复读取，保存并验证 ctime，读取失败后重试 | 降低网络 I/O，保留上次成功的内容索引 | 联合适配 ContentIndex 与持久化；覆盖 mtime 不变但需要重试、零 ctime、删除、重新连接等情况；不能仅覆盖 ServiceEngine |
| P1 | 内容根目录及独立排除项、空范围/空类型语义、卷事件取根目录并集 | 修复仅配置内容目录时元数据缺失和索引范围不一致 | AppSettings、桥接、扫描范围和卷事件成组移植；保留本 Fork 的隔离缓存及有界事件邮箱 |
| P1 | Unicode 路径协调与内容大小写折叠 | 支持规范等价路径及 Straße/STRASSE 等匹配 | 与全文缓存 v5 一起适配；旧缓存会重建一次，应计入启动与重建内存验收 |
| P2 | 文件名/内容搜索切换、内容与文件名联合命中排序、统一结果列表 | 改善日常内容搜索体验 | 手动合并 SwiftUI；保留本 Fork 的多选、拖拽、批量重命名和 Finder 标签行为 |
| P2 | 短词内容搜索、可配置开关和快捷键 | 允许搜索 1、12、单字母等 | 保留短词每批最多 4 个候选读取、取消和结果上限；NAS 常见短词仍可能较慢，须单独测量 |
| P2 | 查询状态与导出修复、Swift/桥接/本地化回归 | 避免导出旧查询结果，扩大功能覆盖 | 随对应功能移植测试；本轮已采用上游将单次耗时比较改为诊断输出的修正。已有 Fork 版本与文件操作测试继续保留 |

## 需要保留本地实现的部分

上游 `ServiceEngine+Content.cpp` 仍先构建全量 `allIndices` 和 `fileEntries`；重扫使用全量 `vector<FileRecord>`，差异比较中使用内存 `freshPaths`/`existing`，内容路径也为内存列表。直接采用这些容器会退回本轮正在消除的分配模式。应保留磁盘结果暂存、每批 512 条路径、压缩映射倒排表和有界文件事件消费。

`SearchEngine` 和 `ServiceEngine.cpp` 即使 Git 自动合并成功，也不代表其容器类型、快照生命周期及锁顺序已经兼容；必须按数据流复核并重跑全套检查。

版本号、发布说明、上游下载链接、官网和截图不作为代码修复顺带发布。用户尚未授权新的 Fork 发布版本。

两侧变更日志编号 159–162 重复；整合时需要重编号并更新引用与目录。不能只处理 Git 文本冲突，否则文档检查仍会失败。

## 顺序与验收

1. 本轮已完成有界存储和磁盘差异重扫的本地实现与提交，并记录真实重扫后的整应用 footprint。
2. 在隔离整合分支依次适配 P0/P1 稳定性、范围和缓存变更，再合并 P2 界面。
3. 验证无变化重扫不新增墓碑/WAL、记录 ID 保持，增删改与 Unicode 路径正确；检查全文失败重试、卷挂载/卸载及取消。
4. 重跑核心、Swift、桥接、本地化、版本和文档检查，并构建测试 App。按原扫描范围与实际全文配置分别测空闲、重扫后、查询后和重建峰值。
5. 80 MB 验收使用整应用及辅助进程的 macOS physical footprint；短期低值不代替 24 小时稳定性验证。

## 来源

- [1.12.06 正式发布说明](https://github.com/ying-zhang/MacEverything/releases/tag/v1.12.06)
- [集中功能提交 b0fe4e2](https://github.com/ying-zhang/MacEverything/commit/b0fe4e29e66df159baf7ab891eaa3c2f0bdbde47)
- [SMB 轮询保留未变化内容](https://github.com/ying-zhang/MacEverything/blob/v1.12.06/docs/changelog/159-smb-content-reconciliation.md)
- [短词内容查询与卷事件](https://github.com/ying-zhang/MacEverything/blob/v1.12.06/docs/changelog/164-short-content-queries-and-volume-events.md)

本轮已移植 SMB/NAS 内容修复及独立目录和排除项。[实现与内存复测](../changelog/167-nas-content-scopes.md)
