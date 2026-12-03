# Runtime message bus and Strategy quote delivery

1. Add a fixed-capacity in-process bus backed by the existing SPSC queue.
   Configure subscribers before starting threads. Match by tenant and message
   kind. Reserve every matching slot before publishing. Verify that one full
   subscriber leaves the others untouched.
2. Encode the normalized quote and simulation evaluation clock into the
   existing message envelope. Feed decoded, source-matched observations into
   the Strategy owner through its usual producer entry point. Keep the local
   submission ID separate from the source sequence and network event ID.
3. Run the same quote via the bus, a Unix child process and a TCP loopback
   child process. Drive each to a QD1 receipt and through the existing
   simulated route, then verify recovery and economic state. Backpressure
   keeps a received frame available for retry.
4. Verify the standalone Runtime, relocated SDK, and platform in Debug
   and Release. Review the patch and check all four CI jobs before merging
   the integration branch. A second subscriber in another business domain
   and any off-host routing are further acceptance work.
