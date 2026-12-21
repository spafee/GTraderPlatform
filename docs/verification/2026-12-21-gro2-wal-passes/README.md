# #337 独立见证下的 GRO2 WAL 源文件核验

基线 3aeb464d。在现有 verify_storage_witness 内对一个 425 字节的打包源、404 字节的活动帧和四帧段宽做离线验证。Ready 和 Claim（append_unknown_if_ready）各有一个成功样本及三个独立故障样本。探针按设备与 inode 选取锁定源，要求每次读取从前一次结束位置接续，读完整文件才可从零重新开始。故障只改变指定一遍最后一个字节的读取结果，未改写文件。探针关闭后再读保留切点。

| 遍次与调用路径 | 单次成功时原始源读取与逐字节比较 | 注入反例 | 判断 |
| --- | --- | --- | --- |
| 1 read_plan_status → healthy 或 verified_frame_at | 425 B | 返回 Unavailable，活动文件和切点不变 | 保留，阻止依据不一致的历史判断新计划或领取 Ready |
| 2 append_verified_frame → bytes_match | 425 B | 返回 IoError，活动文件增加一帧，切点不动 | 保留，第一遍无法证明同步期间源未变化 |
| 3 retain_current_cut → healthy | 425 B | 返回 IoError，活动文件与切点都已推进一帧 | 保留，前一遍不覆盖保留回调与见证更新，禁止给调用方成功答复 |

第二、三遍失败后，同一写入器的后续 Ready 和 Claim 均被拒绝。切点推进不能当作调用方已收到成功答复。成功时这三遍均经 split_matches_locked_source 对源逐字节比较，该源比较循环不执行摘要计算。归档副本、见证和活动段的其他摘要与读取未计入此列。失败样本的读取字节也不代表已成功核验字节。

四份日志分别保留 macOS 和 Linux 的 Debug、Release 结果。calls 为目标文件成功 pread 次数，bytes 为返回字节，ns 为含探针的整个操作耗时，不能当成某遍独占耗时。普通对共 6 遍，合计 2550 B。另一个轮换样本中，封存与接续恢复分别读了相当于 3 和 15 份原始源的字节。轮换只记录实测值，不将其固定为最少遍数。测试依赖摘要支持，复核时每份日志应有 10 条 wal-scan。

## 复现

```sh
for cfg in Release Debug; do
  cmake -S . -B ../wa21-$cfg -DCMAKE_BUILD_TYPE=$cfg
  cmake --build ../wa21-$cfg --parallel 5 --target gtrader_gro2_wal_v1_test
  ctest --test-dir ../wa21-$cfg -V -R '^gro2_(wal|loaded_rotation_crash)_v1$' --no-tests=error
done
```

Linux 使用测试目录内的 C/C++ sysroot 和 curl 头文件，配置指定 CURL_INCLUDE_DIR 和 CURL_LIBRARY。两端每种配置均通过 2/2。未修改提交实现。该夹具覆盖 WAL 直接调用，不能据此分解 Storage Owner 整对的全部 21 次核验。跨代斜率、镜像预算、长稳和原滚动门槛仍待单独验收。
