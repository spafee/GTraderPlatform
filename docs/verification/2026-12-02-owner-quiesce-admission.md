# Owner admission closes on quiesce request

Issue #73 offline simulation slice. `retire_route_ports()` now closes producer admission on the first owner request, including when a previously accepted command is waiting for durable completion or a simulated Gateway response. The owner continues to tick those accepted commands and may retry port retirement once they finish. A non-owner request and a request after port retirement do not change admission.

The `owner_durable_quiesce_pending_v1` regression runs the existing Risk/OMS, durable worker, Outbox, simulated Gateway, Ingress, and Projection chain. It requests quiescence with two queued commands and a blocked durable completion, checks that a new submission is rejected, then checks the accepted commands complete and the route port can retire. Before the implementation change, this test failed at the new-submission assertion.

This slice does not establish the full public Quiescing/Draining/Stopped/Faulted lifecycle, process restart recovery, live venue behavior, or cross-host fencing.

Local AppleClang validation: `cmake -S . -B /tmp/gtrader-20261202-quiesce-debug -DCMAKE_BUILD_TYPE=Debug`, full `cmake --build ... -j6`, then serial `ctest --test-dir ... -j1 --output-on-failure`: 83/83 passed. The same configure/build/test sequence with `Release` also passed 83/83. An initial Debug `ctest -j2` run passed the new test but failed an existing `async_grc1_outbox_gateway_v1` stop-response assertion (82/83); that test passed in isolation and in the serial full run. The scheduling sensitivity remains unproven and is not claimed fixed here.

After main advanced through PR #107, the integration branch merged that baseline without rewriting history. Both independent test modes in `owner_durable_boundary_v1_test.cpp` were retained. The merged Debug and Release full builds and serial CTest passed 84/84 each. CI for this new merge HEAD must be evaluated separately from the earlier PR HEAD.
