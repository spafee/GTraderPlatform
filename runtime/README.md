# GTraderRuntime SDK

GTraderRuntime 0.1.0 is a source and static-library preview of the C++20
Trading Runtime for Linux and macOS. The SDK can be built using just this
directory. It depends on the C++ standard library and the system thread
library. Authenticated TCP additionally uses CommonCrypto and Security.framework
on macOS or OpenSSL Crypto and `getrandom` on Linux.

The installed API provides `EventEnvelopeV1`, `BoundedSpscQueueV1`,
`InMemoryPartitionExecutorV1`, `InMemoryPartitionEventLoopV1`,
`HotPathIoScopeV1`, `SingleProducerAdmissionV1`, Journal File I/O and
framed replay, and the Runtime message framing and stream port. The runtime
leaves event meanings, business state and
durability to its caller. POSIX retirement fencing and the simulated epoch
fence are internal to the platform build.

## Build and install

Use CMake 3.20 or later and a compiler with C++20 support. From this directory,
use a dedicated installation prefix for each configuration.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /absolute/path/to/gtrader-runtime
```

## Create a release archive

```sh
cpack --config build/CPackConfig.cmake -C Release -B dist
```

The TGZ contains the SDK installation tree. CPack places its SHA-256 checksum
alongside the archive. Unpack it and use the extracted directory as the
package prefix.

## Consume the SDK

A consumer can link the installed target using its package prefix via
`-DCMAKE_PREFIX_PATH=/absolute/path/to/gtrader-runtime`.

```cmake
find_package(GTraderRuntime 0.1.0 EXACT CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE GTraderRuntime::runtime)
```

The SDK also exposes the same target when included with `add_subdirectory`.
Embedded builds skip SDK testing and installation by default. Parent projects
can opt in with `GTRADER_RUNTIME_BUILD_TESTS` and `GTRADER_RUNTIME_INSTALL`.
Build the application and the package for compatible architectures and with
compatible compiler and C++ standard-library settings. Rebuild consumers when
changing SDK versions. The preview version check requires an exact version
when the caller specifies one.

See [the sample consumer](tests/consumer/main.cpp) for a queue delivering an
event to a partition event loop. A CTest case installs the SDK, moves the
installation prefix, then builds and runs that consumer using the moved
package. A second test verifies the archive checksum, unpacks the SDK and
runs the same consumer against the extracted files. Both tests reject an
incompatible version and a missing package. They also check that exported
targets omit the source path and platform-internal fencing headers are absent.
Platform CI builds and runs Strategy and execution owner tests against the
installed SDK on Linux and macOS in Debug and Release.

The queue is volatile. Keep its producer and consumer bound to their
respective threads and stop both before destroying it. The partition owner
calls the event loop, whose completion and transition callbacks must be
nonblocking. Plugins, persistent replay, cross-host fencing and ABI stability
remain outside the 0.1.0 SDK contract.

`StreamMessagePortV1` adopts a connected Unix or TCP descriptor and makes it
nonblocking. A worker owns the port, buffers one message in each direction
and polls it outside the trading owner tick. Send completion confirms local
socket acceptance. The application supplies peer authentication and its own
business acknowledgement. The raw TCP port is for explicit offline fixtures.

`authenticate_tcp_client_v1` and `authenticate_tcp_server_v1` consume a
connected IPv4 or IPv6 TCP descriptor and require the same configured
tenant, partition, producer, kind, epoch and 32-byte source key. They perform
a bounded three-frame challenge/response on a worker before returning a
session. `AuthenticatedTcpSenderV1` and `AuthenticatedTcpReceiverV1` bind
each application frame to that session with an ordinal and HMAC-SHA-256.
The receiver rejects a wrong source, altered MAC or replay before exposing
the original borrowed message. The key is provisioned by the caller; this
SDK does not dial, listen, distribute keys or encrypt traffic. Local send
completion is not a business acknowledgement or cross-host fencing proof.
If the crypto backend is disabled, authentication fails closed.

`InProcessMessageBusV1` publishes the same message frame to fixed subscriptions
by tenant and message kind. Each subscription has one bound consumer and a
configured number of slots. If one matching subscription is full, the producer
can retry the whole publication after consumers free space. Consumers hold a
borrowed view until they discard the message.

`MessageBusSubscriptionV2` adds optional exact partition and producer selectors;
zero in either field means wildcard. V1 subscriptions retain their existing
layout and wildcard behavior. These selectors filter delivery but do not
authorize a business fact. `SourceBoundUnixReceiverV1` owns an AF_UNIX
connection and checks its peer UID/GID and configured envelope source before
returning a borrowed frame. A wrong source closes the connection. Shared
UID/GID processes can impersonate one another's source IDs, so independent
local authorities need distinct OS identities. The opt-in authenticated TCP
gate binds one configured source to a shared key; raw TCP remains unbound.
The sender must keep the connection open through receiver adoption; a peer
that disconnects before credentials can be verified is rejected.
