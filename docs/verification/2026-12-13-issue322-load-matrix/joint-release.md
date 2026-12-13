# Joint Release verification for Issue 322

On macOS with AppleClang 21.0.0, the local tree
`78cf704e6ca388d84bf21fdb81717e68773bd12a` combined the following commits in order.

1. Start at [#329](https://github.com/spafee/GTraderPlatform/pull/329) `820aecb5565135e12c0470c4797645de5d93b1ef`.
2. Merge [#327](https://github.com/spafee/GTraderPlatform/pull/327) `02a5efc78c15750fc61f41f3d02fe9d3d56012cb`.
3. Merge [#333](https://github.com/spafee/GTraderPlatform/pull/333) `d40b14615401a31ef582664e99f446eacad037c2`.

Both merges applied cleanly. The joint tree was detached and clean after execution.
The workflow filter and this report were added separately.

| Release configuration | Result |
| --- | --- |
| Entire platform built from source, serial CTest | 222/222 in 199.20 s |
| Standalone copy of runtime, separate build | 28/28 |
| Installed Runtime consumer, Host Group and verified file cut | 14/14 |
| Installed Runtime consumer, expanded CI selection including those 14 | 27/27 |

The installed consumer used GTRADER_USE_INSTALLED_RUNTIME=ON and CMAKE_PREFIX_PATH
pointing at the standalone installation. The expanded selection includes dual
Execution recovery, settlement of the subsequent order, retained rotation during
Strategy load, and the Risk and Position checkpoint cut contract. The source
suite also includes plugin_abi_v1 and gro2_loaded_rotation_crash_v1.

The two consumer selections overlap. These results cover local Release
simulation. GitHub CI, independent review and post-merge main results must be
checked at the relevant revisions.

After integrating the locked-source block change at a3c7d0d4, the local
joint tree `eee3fbf32cc11dd2f25c9cb6576fe7cd4714d05f` passed a fresh
serial Release CTest run (222/222 in 106.07 s). The standalone and installed
SDK results above refer to the earlier tree.
