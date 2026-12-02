# PipeWire GenTL Producer

`PipeWireGenTL.cti` exposes configured PipeWireAO feeds as GenTL devices on
Linux. Each device has an independent stream carrying packed Mono16 pixels.

## Build and install

Use CMake 3.20, a C++20 compiler, pkg-config, PipeWireAO development files with
the ndarray and typed metadata APIs, and GenTLProducerCore 0.2.8 or newer.

```sh
cmake -S . -B build -DGENTL_PRODUCER_CORE_SOURCE_DIR=../GenTLProducerCore
cmake --build build --parallel
cmake --install build --prefix "$PWD/install"
```

For an installed Core package, use `CMAKE_PREFIX_PATH` instead of the source
override. Set `PKG_CONFIG_PATH` and the dynamic loader search path if
PipeWireAO is outside the system prefix.

## Configure and acquire

Set `PIPEWIRE_GENTL_CONFIG` before loading the CTI. Each whitespace-separated
row specifies a unique device ID, source node name, source port name, width,
height, and an optional pair of exposure time in microseconds and frame rate
in hertz. IDs may contain up to 63 ASCII letters, digits, periods, hyphens, or
underscores. Blank lines and comments beginning with `#` are allowed.

```text
# DeviceID node.name port.name Width Height [ExposureTime AcquisitionFrameRate]
camera     sim-a     output_1  320   256    100000       10
```

Use `pwao-link -o` to find source port names. The source must publish a packed
row-major `U16_LE` ndarray with shape `[Height, Width]`. The PipeWireAO core
must permit the producer to link to that output.

```sh
export PIPEWIRE_GENTL_CONFIG="$PWD/devices.conf"
iris-gentl acquire 10 --cti "$PWD/build/PipeWireGenTL.cti" --serial camera
```

Arm capture with `DSStartAcquisition` and use the remote GenApi acquisition
commands to gate delivery. Stop and restart after a source disconnect.
The producer uses a preallocated staging frame, so slower consumers may
observe frame gaps.

With fixed timing, the negotiated rate must match the configured rate. Frames
must carry a valid `AcquisitionIdentity` and matching `ExposureTiming`.
The producer reports the source frame sequence and realtime exposure-completion
timestamps in nanoseconds. Untimed feeds use local frame numbers and host
monotonic arrival timestamps.

## Test

Set `PIPEWIRE_GENTL_INTEGRATION_TESTS=ON` to run the Iris test against an
isolated PipeWireAO core. Use `IRIS_INCLUDE_DIR` and `IRIS_LIBRARY` if needed.
Enable `PIPEWIRE_GENTL_FETCH_GENAPI_SCHEMA` to validate the XML against the
official EMVA GenApi 1.1 schema, or supply a local schema via `GENAPI_SCHEMA`.
Run `ctest --test-dir build --output-on-failure`.
