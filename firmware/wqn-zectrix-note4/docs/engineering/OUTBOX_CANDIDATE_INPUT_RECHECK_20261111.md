# R-08：候选发布前复核全部输入（2026-11-11）

`outbox_candidate.generate()` 在 native 编译/重放前核对 source、回执和 plan。
原来重放后仅重新核对 source；只有提供 NVS 补充证据的路径才重新计算审查计划，且两种路径
都没有重新核对 plan 文件的原始字节。这使输入在长时间 native 工作期间变化后仍可能发布
`native_candidate_prepared` 成功 manifest，引用的回执或 plan pin 已不再满足。

使用真实 native driver 完成重放后，分别给回执 JSON 或 plan JSON 追加一个空格即可复现。
JSON 语义未变，但独立固定的 SHA-256 已改变。修复前新增两项测试均错误成功；没有把
这个问题描述为已发生设备写入，候选原本仍保持不可安装。

## 修正与验证

在 `finish_output()` 发布成功 manifest 前：

1. 所有路径重新执行原审查计划，包括全部 source/回执绑定及可选 NVS 复验。
2. 再次检查 plan 目录只含原来的 plan.json，拒绝符号链接目录或额外文件。
3. 重读 plan.json，核对原始 SHA-256 和与重新计算计划的一致性。

失败保留 `.incomplete` 和已有诊断/候选字节，不发布成功 manifest、不修改输入、不删除或
重签旧证据。已有 NVS 计划变化错误码保持兼容。新负例分别跳过最终回执复验、最终 plan pin
校验；必须完成断言后退出1，基础设施/编译/超时错误不算检出。

本批是主机工具修复，不改 C++ 运行时代码、传输合同、候选格式或安装权限。
Word/Note、CLI 生成与独立复验、NVS facts/candidate 和旧语义负例属于受影响验证范围；
实际结果和 SDK/M8/profile/UI 栈记录见工作区 `doc/r08-candidate-inputs-20261111/`。
固定 `.4` 离线工具包不包含本修复。native 构建回执包含工具源码哈希，因此新版独立校验器
也会拒绝引用旧工具哈希的候选。保留旧候选和全部输入，使用同一组独立固定的输入在新目录
重新生成，再执行 verify-candidate；不要改签旧 manifest 来绕过。没有自动更新任何旧清单、
刷机包或候选。

最后复验是发布前的确定检查点，不能防止操作系统或其他进程在它之后再次改动文件；每次
消费仍须验证独立固定的 pin，并保留输入目录的受控访问。它不证明来源真实或设备状态未变。

## 未改变的后续要求

设备身份/源状态复验、真实认证回执、候选接收、持久 intent、checkpoint先于ACK journal、
读回/中断重入/回滚和 HIL/独立审查仍待完成，`repair_authorized=false`、
`installation_ready=false` 不变。维护态是否直接只读联网，或保持离线使用签名许可，
仍须明确策略后才能完成对应授权接口；本批没有替这个决定引入默认授权。
