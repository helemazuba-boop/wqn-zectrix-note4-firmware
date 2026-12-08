# 从逻辑导出发起只读历史核验

固件恢复界面与电脑端工具共同使用本次启动中已完整交付的逻辑导出。恢复界面显示导出已保存后，短按确认进入计划接收。启动下方工具，再在设备上按住确认满两秒并松开。可用下键核对导出的设备身份及摘要。

```sh
python3 scripts/send_recovery_verification_plan.py \
  --windows-port COM7 --bundle "$wqn_evidence_bundle" \
  --manifest-sha256 "$wqn_manifest_sha256" \
  --kind word --mode sequential \
  --user-id "$wqn_user_id" --device-id "$wqn_device_id" \
  --session-id "$wqn_session_id"
```

使用逻辑导出工具返回的 `evidence` 目录及 `manifest_sha256`。用户、设备和会话参数用已核对的完整 UUID。Note 用 `--kind note`，离线 Word 用 `--kind local-word`，离线洗牌额外提供 `--eligibility-round` 对应的完整回合 UUID。需要选择归档里的备份时用对应的 `--session-backup`、`--journal-backup`、`--descriptor-backup` 或 `--eligibility-backup`，设备仍会独立复查原件和备用源资格。电脑端复验完整导出，并复用无复位的串口通道。USB 协议上传范围、身份和源文件摘要。

设备接收计划后显示数据域、模式和完整会话编号。核对后按住确认满两秒并松开，才会启动联网。计划接收最多 60 秒，成功后 120 秒内可在设备确认一次。上键可取消，回到导出结果可重新接收。只读核验共用 90 秒绝对时限。

协议行使用 `WQVP1`。设备发送 `O` 行，包含一次性挑战、capture ID、MAC、ELF 和已保存清单摘要。电脑只在四项导出身份一致时发送一次 `P` 行，包含该挑战、范围、三项 UUID 及固定文件角色的大小和 SHA-256。设备以 `A` 行回显挑战，表示计划帧到达。后续设备显示、确认及核验各有独立结果。设备从本地原件推导会话，再与已确认的会话比较，取得匹配后才向云端查询。

## 多个 Word 会话

先在设备暂存候选。将每个会话的模式、完整 UUID 和源文件选择写入 JSON 数组，顺序与候选的 `checkpoint-00.v1` 等文件一致。一个计划可包含两到七个不同模式的 Word 会话，共用账号、设备和日志副本。Note 的当前会话使用单会话计划。

```json
[
  {"kind": "word", "mode": "sequential", "session_id": "11111111-1111-4111-8111-111111111111"},
  {"kind": "word", "mode": "random", "session_id": "22222222-2222-4222-8222-222222222222"}
]
```

`kind` 可用 `local-word`，并按需要填 `session_backup`、`descriptor_backup`、`eligibility_round` 和 `eligibility_backup`。日志副本仍通过命令参数选择。

```sh
python3 scripts/send_recovery_verification_plan.py \
  --windows-port COM7 --bundle "$wqn_evidence_bundle" \
  --manifest-sha256 "$wqn_manifest_sha256" \
  --user-id "$wqn_user_id" --device-id "$wqn_device_id" \
  --sessions-file "$wqn_sessions_json" \
  --candidate-manifest-sha256 "$wqn_candidate_manifest_sha256"
```

设备逐页显示会话。下键查看下一项，最后一页呈现后才可长按确认。电脑端先发送带会话数和候选清单摘要的 `B` 行，再逐个发送 `P` 行和结束 `E` 行。完整接收才回送 `A`。设备逐个验证 checkpoint、证明和云端回执，并在最后一个会话联网结束后重新核对全部原件和同一份暂存包。候选 ACK 必须全部归入已确认的会话。

本地 Word 会话使用确认过的整段描述符重放日志。续学位置越过落盘窗口时，候选从下一词起保存最多 32 项。已完成的词段保留尾部窗口以及窗末位置。洗牌还需核对该会话冻结的轮次文件。候选证明记录设备会复查的描述符及轮次文件摘要。

## 已发布日志全部不可用

用同一次逻辑导出的离线审查计划和独立保存的计划摘要。保留上面单会话命令的会话、账号、设备和描述符参数，再传入 `--damaged-review "$wqn_review_dir/plan.json" --review-sha256 "$wqn_plan_sha256"`。电脑按该会话的待复验记录分组，每次最多 16 条。可用 `--damaged-page 2` 查看和发送下一组。日志来源由计划中每条记录的原始位置决定。

`WQVP1` 先发 `D` 声明会话和数量，再发每条 `F` 的来源角色、文件偏移、原始帧摘要、序号、云端观察编号与请求编号。完整收到 `E` 才回送 `A`。在设备界面核对会话和条数并完成物理确认后，设备重扫已发布副本，检查暂存、拒绝文件与同序列冲突，再核对实际会话、词包及已认证的历史回执。联网结束重新核对逻辑导出和逐条原件。结果记录匹配、缺失及冲突计数，设备保留原始字节和现有检查点。

候选安装、掉电重入、回滚与实机验收仍在推进。
