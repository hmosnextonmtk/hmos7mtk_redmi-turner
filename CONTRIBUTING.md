# 贡献说明

## 范围

本仓库只接受**自有源码/脚本/文档/补丁**。以下内容一律不接受：

- 任何厂商二进制、固件、`.so`、`.ko`、`.img`、`.hap`/`.hsp`、`.zip`；
- HarmonyOS 7 donor、小米 OTA、OnePlus 参考项目的文件或解包内容；
- HUKS/TEE 第三方实现；
- 签名私钥、AVB 密钥、设备备份镜像；
- 从参考项目复制的代码/文档（包括注释中的逐行对照）。

## 提交前

```bash
bash tools/check_oss_tree.sh            # 必须通过
bash tools/check_oss_tree.sh --strict-vendor   # 仅供你自己检查，文档会命中
```

- 新增文件若在代码/脚本中提及厂商或参考项目名称，请在 `tools/vendor_refs.tsv`
  写明原因；更推荐改成中性描述。
- 新文件请加 `SPDX-License-Identifier: Apache-2.0`（除非沿用第三方许可）。
- 涉及 Mesa 派生代码的补丁：保留 MIT 头与 hmos2sweet 的 Apache-2.0 声明。
- 更新 `OSS_FILELIST.md`（可参考 `docs/PROVENANCE.md`）。

## 来源声明

请遵守 `docs/PROVENANCE.md`：参考一加13/PJZ110 项目的非 DSU 部分已取得再分发
许可，可以随包保留并署名；**DSU 引导/加载与 DSU token 桥部分不允许开源**，不要
加入（已移除文件清单见 `docs/PROVENANCE.md` §2）。新增参考来源请在
`docs/PROVENANCE.md` 与 `ATTRIBUTION.md` 中注明。
