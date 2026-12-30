# third_party/ 说明

本目录只保存**第三方来源指针**，不包含第三方源码或二进制。

- `mesa/SOURCE.md`：Mesa 26.1（hmos2sweet）与 Mesa 26.3（Alhkxsj/PECABOO
  kbase fork，`kbase-20261208`）的来源、提交、许可证与补丁位置；
- 补丁本体在 `patches/mesa-26.3-ohos-panfrost.patch`；
- 完整的第三方许可证/版权声明见仓库根目录 `NOTICE` 与 `ATTRIBUTION.md`；
- 本项目不包含 Mesa 源码/二进制、Linux 内核源码、OpenHarmony 源码或任何厂商
  固件。

为什么 Mesa 补丁不放在这里：为了让"第三方内容"与"我们的补丁"在目录上清楚分开，
补丁统一放在 `patches/`，本目录只留指针与声明。
