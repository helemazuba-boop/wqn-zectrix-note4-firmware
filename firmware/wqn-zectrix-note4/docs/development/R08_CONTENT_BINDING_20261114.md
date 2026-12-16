# R08 原件/全部观察/真实包成员联合核验（2026-11-14）

`ReadRecoveryContentStateOnOwner` 在同一 StorageService 事务中串接实际读取链：
固定会话原件、NVS/default-scope/暂停代次、完整 journal、材料策略、真实 pinned
包成员、原生重放、暂停覆盖和 NVS 再查。请求、预算复制；和旧 native-only 入口
共用递归保护。只有实际完成全部步骤才发布新 owner、指纹和三个完成标志。
任何错误均保留先前 owner、所有原始文件和已接受事实。

新的成员步骤发生在原生重放之前，以 ORIGINAL source 的 snapshot 为准。
逐个读取真实包并完整核验，不使用会重建/修复/清理的普通加载器。
最多同时保有一个包索引，另外使用最多16948字节的受检计数工作区；
不复制 journal，不分配普通 C++ 字符串/向量。
该上界是记录总数加候选上限的保守界，不代表16948条引用都是合法原生材料。
Word待处理容量8192、Note1000和恢复记录总上限16448均保持不变。

每个源候选，以及完整原始观察历史中每条同 SID 观察，都必须在固定包集合中
出现且仅出现一次，并保留精确 UUID 字节。候选 scope 必须等于命中包的真实
scope；跨包同 ID 或大小写 UUID 别名拒绝，不将它们归一化后当成成功。
早于 source.next_sequence、ACK、suspended、marker归约后退出当前分组的
历史均不跳过。其他 SID 显式计数，仍需其自己的来源/回执，不能借用本会话包。
完全相同的pending重复已由journal Feed逐字节比对并折叠，成员证明覆盖同一事实；
源摘要仍覆盖所有原始记录，禁止据该逻辑索引重编码原始journal。
指纹增加实际选中文件名、完整字节量/摘要、成员数和源声明 pins；相同摘要别名
按稳定名称选取，不由目录枚举顺序决定。

`FindUuid` 仅供发现逻辑 UUID 别名，调用者仍须比较原始字节。
原 `Find` 仍只返回精确 ID，不改变既有调用语义。两个入口均为内部维修前置库，
普通启动/UI/学习/实际维修控制器还未连接；旧 native-only 入口仍明确不证明内容。

本批证明的是引用成员关系，不是完整域准入。尤其不证明未引用成员的跨包
全局唯一性/规范遍历顺序、descriptor、历史不可变资格/轮次、独立 READY 注册表
pack_revision、actor/认证、云端回执或维修授权。
`session_pack_revision` 仅保留原件声明，本地包头不能独立证明它。
未注册离线会话不能被当作损坏，也不能上传/注册来补造证据。

主机测试运行实际 production source/policy/pack/replay 和 SDK cJSON/CRC，
原记录由冻结原生 producer 生成。NVS/VFS/时钟/owner/预算为明确端口，
不替代真实 SPIFFS、RTOS、TLS、EPD、容量峰值或掉电/HIL。
覆盖32固定包、500候选、完整合法恢复记录样本及非法待处理容量拒绝；
两个代表性单包链路逐点注入全部 PSRAM/cJSON/SHA 调用失败。
语义负例必须完成断言失败；编译器、Sanitizer、Python异常和超时不作检出。

下一步继续真实 descriptor/不可变eligibility/轮次及独立actor/历史pins，
然后 owner外HTTPS、流式原件/上下文复查、独立staging语义核验、物理同意、
durable intent/checkpoint先于ACK、readback、重入/回滚和独立设备验收。
两个最大journal owner已约7.3MiB，再加包索引可超过8MiB PSRAM；
网络后不能直接持有旧最大对象再做完整第二份重读来推定容量可用。
本批不改变存储格式、普通分配策略、固定val-20261114.3包或云端版本，
没有联网调用真实模型、推送、部署、刷机或维修真实数据。R08和整体目标仍未关闭。

本批另修复了来源准入的一处回退漏洞：完整规范记录若超过当前pending+suspended
容量，原生Finish返回INVALID_SIZE，旧来源层把它归为损坏而可选择旧备份。
现在来源层将这种完整但不支持的材料保留为INVALID_STATE，拒绝备份准入；
原生Finish本身、格式、容量上限和确实损坏材料的既有政策不变。
