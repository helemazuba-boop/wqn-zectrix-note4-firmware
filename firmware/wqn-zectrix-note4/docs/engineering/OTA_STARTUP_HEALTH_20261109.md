# R-15：OTA 启动健康检查与元数据读取（2026-11-09）

原审计为政策/OTA 验收项，当前没有 OTA 下载器；不能把普通串口刷写的 skipped 当成设备功能故障。
本批实现可供集成验证的本地政策，尚未证明真实 PENDING_VERIFY、回滚或存储兼容性验收。

## 普通启动与确认

NEW/PENDING 镜像在本地契约自检及已启用的 Audio、AI/Agent、UI、Sync、Power 启动 admission
均通过后，才调用 SDK mark-valid。启动的确认 lease 覆盖 Power 开始到确认结束，阻止普通睡眠穿过
该窗口。离线或未配网不要求网络/提供商成功；已知非待验证镜像不写 OTA 状态。

SDK state getter 会将 mmap 失败归为 NOT_FOUND，还会返回首个同槽记录而非最新同槽记录。
只读检查现在分别保留实际分区 read 错误、最新 running-slot 记录和 SDK active-entry 选择。
UNKNOWN 不等于串口初刷；明确 factory/test 分区、成功读出的双空记录和有充分元数据的首次
OTA 失败回退分别分类。当前已知有效记录仍可容忍损坏的非活动冗余副本。

确认仅写当前运行镜像对应的 active entry；之后读回 VALID，并核对槽位、entry 和 sequence。
同槽旧 VALID 不得掩盖新 PENDING。读取、写入或读回失败不会发布 StartupComplete；普通启动
走既有 fatal 启动错误路径。只读检查本身不擦除、修复、确认任何数据。

## 完成 schema 事务后的主动重启

这一专用兼容性里程碑保留在事务完成之后，业务任务启动之前；它与普通完整服务启动验收不同。
先运行仅含 V3/Word/Problem 内存协议编解码的检查，再按同一元数据规则确认，最后才主动重启。
不在此处实例化 UI page fixtures 或访问它们的存储适配器。纯编解码检查或确认任一步失败，保留
已完成的 schema 事务并进入恢复，不主动重启。没有增加自动格式化、维修或回滚操作。

这仍需要物理矩阵确认：授权 schema 完成后电源中断、回滚到旧镜像的数据兼容性，以及最小重启
健康条件的独立验收。此兼容性检查不能被写成普通全服务健康验收已经通过。

## 证据和边界

实际 SDK reference CRC、bootloader selection、public getter 配合生产 inspector/confirmation
有 56 项原生检查；底层 partition/mmap/write 为端口，并非执行真实 ROM/flash/bootloader。
三个语义负对照分别完成 56 项并失败 5/4/1 项。
实际 app_main/confirmation/SyncService 与纯 codec 检查组合有 WiFi+Agent、WiFi、离线三配置
45/43/40 项，共 128 项；旧 b79e346 源码不满足其中 37/35/32 项。它们是新政策断言，非新增
104 个缺陷。8 个启动负对照、既有保全/schema 启动门禁随受影响 18 项一起通过。
真实的固定协议示例、编解码、行解析及纯检查组合另有 4 个结果通过；破坏 bootstrap device_id 类型的负对照使实际检查返回失败，非布尔结果端口代替成功。
SDK v5.5.6 / ESP32-S3 / ai-local 零 warning，M8/profile17/实际 UI 栈通过。

全量开发门禁与验证线集成仍单独记录。物理 OTA、首次启动故障、确认写失败、睡眠/重启/掉电、
回退和数据兼容性，以及独立审查均 pending；R-15 保留政策项分类，不记作整体关闭。
