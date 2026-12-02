#include <iris.h>
#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/ndarray-utils.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <time.h>

namespace {

void require(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

void check(iris_status_t status) {
  if (status != IRIS_OK) {
    iris_error_t error{};
    iris_last_error(&error);
    std::fprintf(stderr, "Iris status %d in %s: %s\n", status,
                 error.operation ? error.operation : "unknown operation",
                 error.message ? error.message : "unknown error");
    std::exit(1);
  }
}

constexpr std::array required_metadata{
    SPA_META_Header, SPA_META_AcquisitionIdentity, SPA_META_ExposureTiming,
    SPA_META_ReferenceTimestamp};
constexpr std::uint64_t exposure_ns = 100'000'000;

std::uint64_t realtime_ns() {
  timespec now{};
  require(clock_gettime(CLOCK_REALTIME, &now) == 0, "could not read realtime clock");
  return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000 +
         static_cast<std::uint64_t>(now.tv_nsec);
}

struct Source {
  const char *name;
  std::uint32_t width;
  std::uint32_t height;
  unsigned pixel;
  bool require_metadata = false;
  pw_stream *stream = nullptr;
  spa_hook listener{};
  pw_stream_state state = PW_STREAM_STATE_UNCONNECTED;
  pw_thread_loop *loop = nullptr;
  unsigned rate_hz = 100;
  unsigned timer_phase = 0;
  std::uint64_t sequence = 100;
  std::uint64_t held_completion = 0;
  std::uint64_t reported_exposure_ns = exposure_ns;
  spa_meta_clock timestamp_clock = SPA_META_CLOCK_REALTIME;
  std::array<std::uint64_t, 1024> completions{};

  unsigned row_bytes() const { return width * 2; }
  unsigned size() const { return row_bytes() * height; }

  void create(pw_core *core, pw_thread_loop *thread_loop) {
    loop = thread_loop;
    static const auto callbacks = [] {
      pw_stream_events events{};
      events.version = PW_VERSION_STREAM_EVENTS;
      events.state_changed = [](void *data, pw_stream_state,
                                pw_stream_state next, const char *error) {
        auto &source = *static_cast<Source *>(data);
        if (next == PW_STREAM_STATE_ERROR)
          require(false, error ? error : "test source stream error");
        source.state = next;
        pw_thread_loop_signal(source.loop, false);
      };
      events.process = [](void *data) {
        auto &source = *static_cast<Source *>(data);
        auto *buffer = pw_stream_dequeue_buffer(source.stream);
        if (!buffer)
          return;
        require(buffer->buffer->n_datas == 1,
                "invalid test source plane count");
        if (source.require_metadata) {
          for (auto type : required_metadata)
            require(spa_buffer_find_meta_data(buffer->buffer, type,
                                              spa_meta_record_size(type)),
                    "required source metadata was not allocated");
          const auto record = [&](auto type) {
            return spa_buffer_find_meta(buffer->buffer, type)->data;
          };
          source.sequence += 2; // One upstream frame was dropped between publications.
          const auto completion = source.held_completion ? source.held_completion
                                                         : realtime_ns();
          source.completions[source.sequence % source.completions.size()] = completion;
          *static_cast<spa_meta_header *>(record(SPA_META_Header)) = {};
          *static_cast<spa_meta_acquisition_identity *>(record(SPA_META_AcquisitionIdentity)) =
              {SPA_META_RECORD_VALID, 0, {1}, 1, source.sequence};
          *static_cast<spa_meta_exposure_timing *>(record(SPA_META_ExposureTiming)) =
              {SPA_META_EXPOSURE_DURATION_VALID, 0, 0, source.reported_exposure_ns};
          *static_cast<spa_meta_reference_timestamp *>(record(SPA_META_ReferenceTimestamp)) =
              {source.timestamp_clock, 0, completion, UINT64_MAX};
        }
        auto &block = buffer->buffer->datas[0];
        require(block.data && block.chunk && block.maxsize >= source.size(),
                "invalid test source buffer");
        auto *bytes = static_cast<unsigned char *>(block.data);
        for (unsigned i = 0; i < source.size() / 2; ++i) {
          const auto sample = source.require_metadata && i == 0 ?
              static_cast<unsigned>(source.sequence) : source.pixel + i;
          bytes[i * 2] = static_cast<unsigned char>(sample & 0xff);
          bytes[i * 2 + 1] = static_cast<unsigned char>(sample >> 8);
        }
        *block.chunk = {0, source.size(), static_cast<int>(source.row_bytes()),
                        0};
        require(pw_stream_queue_buffer(source.stream, buffer) >= 0,
                "could not queue test source buffer");
      };
      return events;
    }();
    auto *properties = pw_properties_new(PW_KEY_NODE_NAME, name,
                                         PW_KEY_MEDIA_TYPE, "Application", nullptr);
    if (require_metadata)
      pw_properties_set(properties, "pipewireao.reference-timestamp.event",
                        "exposure-completion");
    stream = pw_stream_new(core, name, properties);
    require(stream, "could not create test source");
    pw_stream_add_listener(stream, &listener, &callbacks, this);
    std::uint64_t storage[128]{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    spa_ndarray_info format{};
    format.element_type = SPA_ELEMENT_TYPE_U16_LE;
    format.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR;
    format.rate = {rate_hz, 1};
    format.n_dimensions = 2;
    format.shape[0] = height;
    format.shape[1] = width;
    std::array<const spa_pod *, 2 + required_metadata.size()> params{
        spa_format_ndarray_build(&builder, SPA_PARAM_EnumFormat, &format),
        static_cast<spa_pod *>(spa_pod_builder_add_object(
            &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(2), SPA_PARAM_BUFFERS_blocks,
            SPA_POD_Int(1), SPA_PARAM_BUFFERS_size, SPA_POD_Int(size())))};
    unsigned count = 2;
    if (require_metadata) {
      for (auto type : required_metadata)
        params[count++] = static_cast<spa_pod *>(spa_pod_builder_add_object(
            &builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
            SPA_PARAM_META_type, SPA_POD_Id(type), SPA_PARAM_META_size,
            SPA_POD_Int(spa_meta_record_size(type)), SPA_PARAM_META_required,
            SPA_POD_Bool(true)));
    }
    constexpr auto flags = static_cast<pw_stream_flags>(
        PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS |
        PW_STREAM_FLAG_NO_CONVERT | PW_STREAM_FLAG_DONT_RECONNECT);
    require(pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags,
                              params.data(), count) >= 0,
            "could not connect test source");
  }

  void wait_for_port() const {
    timespec deadline{};
    require(pw_thread_loop_get_time(loop, &deadline, 3'000'000'000LL) >= 0,
            "could not set source deadline");
    while (state < PW_STREAM_STATE_PAUSED)
      require(pw_thread_loop_timed_wait_full(loop, &deadline) >= 0,
              "source registration timed out");
  }
};

void check_node_map(iris_device_t *device, const Source &source) {
  iris_node_map_t *map = nullptr;
  check(iris_device_node_map(device, IRIS_REMOTE_DEVICE, &map));
  std::int64_t value = 0;
  check(iris_feature_get_integer(map, "Width", &value));
  require(value == source.width, "Width differs from configuration");
  check(iris_feature_get_integer(map, "Height", &value));
  require(value == source.height, "Height differs from configuration");
  check(iris_feature_get_integer(map, "PayloadSize", &value));
  require(value == source.size(), "PayloadSize differs from configuration");
  char text[32]{};
  size_t size = sizeof(text);
  check(iris_feature_get_enumeration(map, "PixelFormat", text, &size));
  require(std::string_view(text) == "Mono16",
          "PixelFormat differs from configuration");
  if (source.require_metadata) {
    double timing = 0;
    check(iris_feature_get_float(map, "ExposureTime", &timing));
    require(timing == 100'000, "ExposureTime differs from CAL observation row 4");
    check(iris_feature_get_float(map, "AcquisitionFrameRate", &timing));
    require(timing == 10, "AcquisitionFrameRate differs from CAL observation row 4");
  }
}

std::uint64_t check_frame(iris_stream_t *stream, const Source &source,
                          std::uint64_t *timestamp = nullptr) {
  iris_frame_t frame{};
  check(iris_stream_wait_frame(stream, 1200, &frame));
  require(frame.status == IRIS_FRAME_COMPLETE && frame.width == source.width &&
              frame.height == source.height &&
              frame.image_size == source.size() &&
              frame.stride_bytes == source.row_bytes() &&
              frame.pixel_format == 0x01100007 && frame.timestamp_ns > 0,
          "invalid GenTL frame metadata");
  const auto *bytes = static_cast<const unsigned char *>(frame.data);
  const auto id = frame.frame_id;
  for (unsigned i = 0; i < source.size() / 2; ++i) {
    const unsigned sample = bytes[i * 2] | (unsigned{bytes[i * 2 + 1]} << 8);
    const auto expected = source.require_metadata && i == 0 ? id : source.pixel + i;
    require(sample == expected,
            "frame samples differ from the PipeWire payload");
  }
  if (source.require_metadata) {
    pw_thread_loop_lock(source.loop);
    const auto completion = source.completions[id % source.completions.size()];
    pw_thread_loop_unlock(source.loop);
    require(frame.timestamp_ns == completion,
            "GenTL timestamp differs from source exposure completion");
  }
  if (timestamp)
    *timestamp = frame.timestamp_ns;
  check(iris_stream_release_frame(stream, &frame));
  return id;
}

} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "expected path to PipeWireGenTL.cti");
  pw_init(nullptr, nullptr);
  auto *loop = pw_thread_loop_new("gentl-test-sources", nullptr);
  require(loop && pw_thread_loop_start(loop) >= 0,
          "could not start source loop");
  pw_thread_loop_lock(loop);
  auto *context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
  require(context, "could not create source context");
  auto *core = pw_context_connect(context, nullptr, 0);
  require(core, "could not connect sources to private core");

  std::array sources{Source{"test-source-a", 8, 4, 0x1234, true},
                     Source{"test-source-b", 5, 3, 0x9876}};
  sources[0].rate_hz = 10;
  const auto arm_time = realtime_ns();
  sources[0].held_completion = arm_time - 2'000'000'000;
  for (auto &source : sources)
    source.create(core, loop);
  for (const auto &source : sources)
    source.wait_for_port();
  auto *timer = pw_loop_add_timer(
      pw_thread_loop_get_loop(loop),
      [](void *data, std::uint64_t) {
        for (auto &source : *static_cast<decltype(sources) *>(data))
          if (source.stream && source.state == PW_STREAM_STATE_STREAMING &&
              ++source.timer_phase % (100 / source.rate_hz) == 0)
            pw_stream_trigger_process(source.stream);
      },
      &sources);
  timespec interval{0, 10'000'000};
  require(timer && pw_loop_update_timer(pw_thread_loop_get_loop(loop), timer,
                                        &interval, &interval, false) >= 0,
          "could not schedule test frames");
  pw_thread_loop_unlock(loop);

  iris_context_t *iris = nullptr;
  check(iris_context_create(&iris));
  iris_device_list_t *list = nullptr;
  check(iris_discover(iris, argv[1], 1000, &list));
  require(iris_device_list_count(list) == 2, "expected two configured devices");
  for (std::size_t i = 0; i < 2; ++i) {
    iris_device_info_t info{};
    check(iris_device_list_get(list, i, &info));
    require(info.tl_type && std::string_view(info.tl_type) == "Custom",
            "unexpected GenTL transport type");
  }
  iris_device_list_close(&list);

  const std::array serials{"camera-a", "camera-b"};
  std::array<iris_device_t *, 2> devices{};
  std::array<iris_stream_t *, 2> streams{};
  for (std::size_t i = 0; i < 2; ++i) {
    const iris_device_selector_t selector{argv[1], nullptr, nullptr,
                                          serials[i]};
    check(iris_device_open(iris, &selector, IRIS_DEVICE_CONTROL, 1000,
                           &devices[i]));
    check_node_map(devices[i], sources[i]);
    check(iris_stream_open(devices[i], 0, &streams[i]));
    check(iris_stream_start(streams[i], nullptr));
  }

  std::uint64_t completion = 0;
  auto source_id = check_frame(streams[0], sources[0], &completion);
  require(source_id >= 102 && completion < arm_time,
          "pre-arm frame was relabeled with a post-arm timestamp or local ID");
  pw_thread_loop_lock(loop);
  sources[0].held_completion = 0;
  pw_thread_loop_unlock(loop);
  const auto next_id = check_frame(streams[0], sources[0], &completion);
  require(next_id >= source_id + 2 && completion > arm_time,
          "source sequence gap or post-arm completion was lost");
  const auto before = check_frame(streams[1], sources[1]);
  check(iris_stream_stop(streams[0]));
  require(check_frame(streams[1], sources[1]) > before,
          "stopping camera-a interrupted camera-b");
  check(iris_stream_start(streams[0], nullptr));
  require(check_frame(streams[0], sources[0]) > next_id,
          "restart lost the source sequence");
  check_frame(streams[1], sources[1]);

  pw_thread_loop_lock(loop);
  pw_stream_destroy(sources[0].stream);
  sources[0].stream = nullptr;
  pw_thread_loop_unlock(loop);
  check_frame(streams[1], sources[1]);
  check(iris_stream_stop(streams[0]));
  require(iris_stream_start(streams[0], nullptr) < 0,
          "start succeeded with missing source");
  check_frame(streams[1], sources[1]);

  pw_thread_loop_lock(loop);
  sources[0].pixel = 0x2468;
  sources[0].rate_hz = 20;
  sources[0].create(core, loop);
  sources[0].wait_for_port();
  pw_thread_loop_unlock(loop);
  require(iris_stream_start(streams[0], nullptr) < 0,
          "start succeeded with the wrong frame rate");

  pw_thread_loop_lock(loop);
  pw_stream_destroy(sources[0].stream);
  sources[0].rate_hz = 10;
  sources[0].reported_exposure_ns = exposure_ns / 2;
  sources[0].create(core, loop);
  sources[0].wait_for_port();
  pw_thread_loop_unlock(loop);
  check(iris_stream_start(streams[0], nullptr));
  iris_frame_t rejected{};
  require(iris_stream_wait_frame(streams[0], 250, &rejected) == IRIS_TIMEOUT,
          "frame with the wrong exposure duration was delivered");
  pw_thread_loop_lock(loop);
  sources[0].reported_exposure_ns = exposure_ns;
  sources[0].timestamp_clock = SPA_META_CLOCK_MONOTONIC;
  pw_thread_loop_unlock(loop);
  require(iris_stream_wait_frame(streams[0], 250, &rejected) == IRIS_TIMEOUT,
          "frame with a timestamp from another clock was delivered");
  pw_thread_loop_lock(loop);
  sources[0].timestamp_clock = SPA_META_CLOCK_REALTIME;
  pw_thread_loop_unlock(loop);
  check_frame(streams[0], sources[0]);
  check_frame(streams[1], sources[1]);

  check(iris_stream_stop(streams[0]));
  check(iris_stream_stop(streams[1]));
  for (std::size_t i = 0; i < 2; ++i) {
    check(iris_stream_close(&streams[i]));
    check(iris_device_close(&devices[i]));
  }
  check(iris_context_close(&iris));
  pw_thread_loop_stop(loop);
  pw_loop_destroy_source(pw_thread_loop_get_loop(loop), timer);
  for (auto &source : sources)
    pw_stream_destroy(source.stream);
  pw_core_disconnect(core);
  pw_context_destroy(context);
  pw_thread_loop_destroy(loop);
  pw_deinit();
}
