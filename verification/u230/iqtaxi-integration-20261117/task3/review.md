# Task3 本地变更复核

按既定顺序执行，不派生子代理；本记录为本地复核，不冒充独立审查。

- 新能力由同一_control及配置/事务锁读取，只有BAD_ADDRESS降为bank缺失；无RF/时间/DMA写。
- 解码仅接受专用API已审计版本和所需feature；未知版本/未来bit不推测新功能；所有安全停止/取消/通用流字段默认关闭。
- 新可选虚方法放在RF/time已有方法之后，不重排既有槽；仍要求新能力调用者的头文件与新库匹配。旧Device/DataStream头未改。
- RF idle修复在setter前拒绝v1/v2 busy/pending/error及未知非零版本；先观察v2红测试，保留v0旧边界；不执行实板busy期间RF写。
- 测试运行真实factory/control/pump，外部PCIe/no-OS边界fake；RX阻塞callback用条件变量，主线程总会放行并join；CTest15秒超时兜底，不宣称支持生产stop。
- 有限fault锁存两方向，拒绝继续提交；不改变既有ring释放策略。内核orphan保留和取消缺口通过源码及驱动离线测试描述，不对板卡故意制造悬挂DMA。
- Task3未整体通过；Task4/5/6暂停；不创建占位异步状态机或伪连续模式。源码/文档/证据范围由最终脚本allowlist检查，旧Task1/2及原板卡运行产物保持。

最终全量验证以verification.json为准。
