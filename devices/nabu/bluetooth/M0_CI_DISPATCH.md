# Phase 14C — M0 BTDIAG 远程 CI 构建启动说明

本文件位于独立 worktree `work-macos27/m0-build`（分支 `nabu-m0-btdiag`），
基于干净提交 `fb11a7f`。**未修改 GPU 主线（`arm64-port`）、未修改 pinned QcaBluetooth、
未写 ESP、未启动设备、未 push、未触发远程构建。**

## 1. 本地已就绪的改动（仅在 m0-build 分支）

| 文件 | 作用 |
|---|---|
| `devices/nabu/patches/xnu/m0-btdiag-emitter.patch` | 在 `osfmk/kern/startup.c:kernel_bootstrap()` 版本打印后，用 `printf` 输出两行 BTDIAG 启动标记（BOOT/M0/HARDWARE_PROBE_DISABLED + NO_* 门控）。无 GPIO/regulator/UART/HCI/固件/Qualcomm 初始化。 |
| `devices/nabu/patches/xnu/series` | 在 `esp-log-critical-exit.patch` 之后插入 `m0-btdiag-emitter.patch`（第 12 位），确保 console→NABULOG2 捕获链已先应用。 |
| `devices/nabu/tests/verify_m0_kernel.py` | 验收脚本：校验 arm64e MH_EXECUTE、BTDIAG 标记、门控 token、禁止项、SHA256/LC_UUID。实测正例 15/15 PASS，篡改标记正确 FAIL。 |
| `.github/workflows/m0-btdiag.yml` | 独立 workflow，复用已验证的 native 构建配方（macos-26-intel / Xcode 26.6 / SDK 26.5），新增 M0 patch 断言 + 内核 BTDIAG 验收 + 单独 artifact。**不动 bringup.yml。** |

M0 patch 已在真实构建树源码上验证：`patch --dry-run` 通过、实际应用含 3 处 BTDIAG、
反向 patch 后与原文逐字节一致（ROUNDTRIP_OK）。

## 2. CI 输入核对（任务 2）

| 输入 | 路径 / 值 | 状态 |
|---|---|---|
| macOS 27.3 IPSW | `/Volumes/Monterey - 数据/Users/UniversalMac_27.3_26C5035r_Restore.ipsw`（27,206,093,542 B） | ✅ 本地既有 |
| 解压 kernelcache | `out/ipsw/26C5035r/kernelcache.decompressed`，SHA `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` | ✅ 与两份 ABI fixture 固定 SHA 完全一致 |
| 系统镜像 / trustcache | `out/ipsw/26C5035r/141-22145-021.dmg`、`141-22233-021.dmg` 及 `.trustcache` | ✅ 本地既有 |
| root policy 三窗口（OS/SystemOS/App 的 trusted-key.bin / manifest.header.bin / verification.json） | — | ❌ **缺失，需你提供** |
| 匹配的 root.local.toml | — | ❌ **缺失，需你提供** |
| workflow runner | `macos-26-intel`（x86_64，历史成功 CI 同款） | ✅ 已验证路径 |
| Xcode / SDK | 26.6 / 26.5（workflow 硬检查） | ✅ 远程 runner 提供 |

> 关键：root policy 三窗口与 root.local.toml 是 native 构建的硬前置（workflow 里
> `test -f` 逐项检查），且**不能伪造**。这两项是 `BLOCKED_BY_INPUT` 的全部内容。

## 3. 需要你提供/授权的东西

1. **PAT**（fine-grained，仅 `tyro-xc/macOS-ForShengTOnabu`）：
   - `Contents: Read and write`（push 分支）
   - `Actions: Read and write`（触发 workflow_dispatch + 下载 artifact）
2. **root policy 三窗口目录** 与 **root.local.toml**：放进仓库后给出 repo 内相对路径，
   作为 `root_policy_dir` / `root_profile` 两个 input 的值。
3. 明确授权我执行 push + 触发（本阶段结束前不会 push/触发）。

## 4. 一键启动步骤（拿到 1+2+3 后）

```sh
# 变量（token 由你提供，不写入仓库）
export GH_PAT='<fine-grained PAT>'
REPO='https://github.com/tyro-xc/macOS-ForShengTOnabu.git'

# A. 用临时 remote push 独立分支（不改 origin，不动 arm64-port）
cd /Users/mzh/WorkBuddy/2026-11-10-19-47-01/work-macos27/m0-build
git remote add dispatch "$REPO"
git push -u dispatch nabu-m0-btdiag

# B. 触发 M0 workflow（root policy / profile 已提交到该分支）
curl -sS -X POST \
  -H "Authorization: Bearer $GH_PAT" \
  -H "Accept: application/vnd.github+json" \
  "https://api.github.com/repos/tyro-xc/macOS-ForShengTOnabu/actions/workflows/m0-btdiag.yml/dispatches" \
  -d '{"ref":"nabu-m0-btdiag","inputs":{"root_policy_dir":"<repo路径>","root_profile":"<repo路径>"}}'

# C. 等构建完成后下载 artifact 并验收（run_id 从 Actions 页或 API 取）
curl -sSL -H "Authorization: Bearer $GH_PAT" \
  "https://api.github.com/repos/tyro-xc/macOS-ForShengTOnabu/actions/runs/<RUN_ID>/artifacts" > artifacts.json
# 下载 nabu27-m0-btdiag.zip 解压后：
python3 devices/nabu/tests/verify_m0_kernel.py \
  --kernel <解压出的 mach.development.bcm2837.unstripped.noctf> \
  --output out/m0-btdiag-final.json
# 期望：PASS 15/15
```

## 5. 回滚

- 设备零改动；不写 ESP、不刷机、不碰 slot。
- 远程：删除 fork 上的 `nabu-m0-btdiag` 分支即可；`main` 与其他分支未动。
- 本地：`git worktree remove work-macos27/m0-build && git branch -D nabu-m0-btdiag`。
- GPU 主线 `arm64-port` 及其 21 个未提交 GPU 修改完全未触碰。

## 6. 完成标准判定

当前为 **BLOCKED_BY_INPUT**：只缺 root policy 三窗口 + root.local.toml + PAT 授权。
三项到位即可 READY_TO_DISPATCH，无需再改代码。
