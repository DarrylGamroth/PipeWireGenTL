#include "capture.hpp"

#include <spa/param/buffers.h>
#include <spa/utils/string.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace pipewire_gentl {

using namespace gentl_producer_core;

Capture::Capture(const DeviceDescriptor &device,
                 std::optional<FixedTiming> timing)
    : name_("gentl." + device.id), width_(static_cast<unsigned>(device.width)),
      height_(static_cast<unsigned>(device.height)),
      stride_(static_cast<int>(width_ * sizeof(std::uint16_t))),
      timing_(timing),
      frame_(device.payload_size_bytes) {}

Capture::~Capture() { stop(); }

bool Capture::start(const std::string &node_name, const std::string &port_name,
                    std::string &error) {
  loop_ = pw_thread_loop_new(name_.c_str(), nullptr);
  if (!loop_ || pw_thread_loop_start(loop_) < 0) {
    error = "could not start PipeWire thread loop";
    return false;
  }
  loop_started_ = true;

  struct LoopLock {
    pw_thread_loop *loop;
    explicit LoopLock(pw_thread_loop *value) : loop(value) {
      pw_thread_loop_lock(loop);
    }
    ~LoopLock() { pw_thread_loop_unlock(loop); }
  } lock(loop_);

  const char *message = connect(node_name, port_name);
  if (!message)
    return true;
  const char *failure = failure_.load();
  error = name_ + " <- " + node_name + ":" + port_name + ": " +
          (failure ? failure : message);
  return false;
}

bool Capture::wait_for(const timespec &deadline, auto ready) {
  while (!failure_.load() && !ready()) {
    if (pw_thread_loop_timed_wait_full(loop_, &deadline) < 0)
      break;
  }
  return !failure_.load() && ready();
}

bool Capture::sync(const timespec &deadline) {
  const int seq = pw_core_sync(core_, PW_ID_CORE, 0);
  return seq >= 0 && wait_for(deadline, [&] { return done_seq_ == seq; });
}

const char *Capture::connect(const std::string &node_name,
                             const std::string &port_name) {
  static const auto core_callbacks = [] {
    pw_core_events events{};
    events.version = PW_VERSION_CORE_EVENTS;
    events.done = [](void *data, std::uint32_t id, int seq) {
      auto &capture = *static_cast<Capture *>(data);
      if (id == PW_ID_CORE) {
        capture.done_seq_ = seq;
        pw_thread_loop_signal(capture.loop_, false);
      }
    };
    events.error = [](void *data, std::uint32_t id, int, int, const char *) {
      if (id == PW_ID_CORE)
        static_cast<Capture *>(data)->fail(
            "PipeWire core disconnected or reported an error");
    };
    return events;
  }();
  static const pw_registry_events registry_events{
      .version = PW_VERSION_REGISTRY_EVENTS,
      .global =
          [](void *data, std::uint32_t id, std::uint32_t, const char *type,
             std::uint32_t, const spa_dict *props) {
            if (!props)
              return;
            auto &capture = *static_cast<Capture *>(data);
            if (!capture.collect_globals_)
              return;
            std::uint32_t node_id = PW_ID_ANY;
            const char *name = nullptr;
            bool output = false;
            if (spa_streq(type, PW_TYPE_INTERFACE_Node)) {
              name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            } else if (spa_streq(type, PW_TYPE_INTERFACE_Port)) {
              name = spa_dict_lookup(props, PW_KEY_PORT_NAME);
              const char *node = spa_dict_lookup(props, PW_KEY_NODE_ID);
              const char *direction =
                  spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
              if (!node || !direction || !spa_atou32(node, &node_id, 10))
                return;
              output = spa_streq(direction, "out");
            }
            if (name) {
              try {
                capture.globals_.push_back({id, node_id, name, output});
              } catch (...) {
                capture.fail("could not store PipeWire registry entry");
              }
            }
          },
      .global_remove =
          [](void *data, std::uint32_t id) {
            auto &capture = *static_cast<Capture *>(data);
            std::erase_if(capture.globals_, [id](const Global &global) {
              return global.id == id;
            });
            if (id == capture.source_port_)
              capture.fail("PipeWire source port disappeared");
          }};
  static const auto stream_callbacks = [] {
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = [](void *data, pw_stream_state,
                              pw_stream_state state, const char *) {
      auto &capture = *static_cast<Capture *>(data);
      capture.state_ = state;
      if (state == PW_STREAM_STATE_ERROR ||
          state == PW_STREAM_STATE_UNCONNECTED)
        capture.fail("PipeWire input stream disconnected or reported an error");
      pw_thread_loop_signal(capture.loop_, false);
    };
    events.param_changed = [](void *data, std::uint32_t id,
                              const spa_pod *param) {
      if (id == SPA_PARAM_Format)
        static_cast<Capture *>(data)->set_format(param);
    };
    events.process = [](void *data) {
      static_cast<Capture *>(data)->process();
    };
    return events;
  }();
  static const auto link_proxy_callbacks = [] {
    pw_proxy_events events{};
    events.version = PW_VERSION_PROXY_EVENTS;
    events.removed = [](void *data) {
      static_cast<Capture *>(data)->fail("PipeWire link was removed");
    };
    events.error = [](void *data, int, int, const char *) {
      static_cast<Capture *>(data)->fail("PipeWire link creation failed");
    };
    return events;
  }();
  static const pw_link_events link_callbacks{
      .version = PW_VERSION_LINK_EVENTS,
      .info = [](void *data, const pw_link_info *info) {
        if (info->state == PW_LINK_STATE_ERROR)
          static_cast<Capture *>(data)->fail(
              "PipeWire could not negotiate the configured link");
      }};

  timespec deadline{};
  if (pw_thread_loop_get_time(loop_, &deadline, 3'000'000'000LL) < 0)
    return "could not set PipeWire connection deadline";
  context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
  if (context_)
    core_ = pw_context_connect(context_, nullptr, 0);
  if (!core_)
    return "could not connect to PipeWireAO";
  pw_core_add_listener(core_, &core_listener_, &core_callbacks, this);
  registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
  if (!registry_)
    return "could not obtain PipeWire registry";
  pw_registry_add_listener(registry_, &registry_listener_, &registry_events,
                           this);
  if (!sync(deadline))
    return "could not read PipeWire registry";

  std::uint32_t source_node = PW_ID_ANY;
  for (const auto &global : globals_) {
    if (global.node_id != PW_ID_ANY || global.name != node_name)
      continue;
    if (source_node != PW_ID_ANY)
      return "source node name is ambiguous";
    source_node = global.id;
  }
  if (source_node == PW_ID_ANY)
    return "source node was not found";
  for (const auto &global : globals_) {
    if (global.node_id != source_node || !global.output ||
        global.name != port_name)
      continue;
    if (source_port_ != PW_ID_ANY)
      return "source port name is ambiguous";
    source_port_ = global.id;
  }
  if (source_port_ == PW_ID_ANY)
    return "source output port was not found";

  if (timing_) {
    static const pw_node_events source_callbacks{
        .version = PW_VERSION_NODE_EVENTS,
        .info = [](void *data, const pw_node_info *info) {
          auto &capture = *static_cast<Capture *>(data);
          if (info->change_mask & PW_NODE_CHANGE_MASK_PROPS) {
            const auto *event = info->props
                                    ? spa_dict_lookup(info->props,
                                                      "pipewireao.reference-timestamp.event")
                                    : nullptr;
            capture.reference_is_completion_ = spa_streq(event, "exposure-completion");
          }
        },
        .param = nullptr};
    source_node_ = static_cast<pw_node *>(pw_registry_bind(
        registry_, source_node, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
    if (!source_node_ ||
        pw_node_add_listener(source_node_, &source_node_listener_,
                             &source_callbacks, this) < 0 ||
        !sync(deadline))
      return "could not read PipeWire source node properties";
  }

  auto *properties =
      pw_properties_new(PW_KEY_NODE_NAME, name_.c_str(), PW_KEY_NODE_VIRTUAL,
                        "true", PW_KEY_MEDIA_TYPE, "Application",
                        PW_KEY_MEDIA_CATEGORY, "Capture", nullptr);
  if (!properties)
    return "could not allocate PipeWire input stream properties";
  stream_ = pw_stream_new(core_, name_.c_str(), properties);
  if (!stream_)
    return "could not create PipeWire input stream";
  pw_stream_add_listener(stream_, &stream_listener_, &stream_callbacks, this);

  std::uint64_t pods[128]{};
  spa_pod_builder builder = SPA_POD_BUILDER_INIT(pods, sizeof(pods));
  spa_ndarray_info format{};
  format.element_type = SPA_ELEMENT_TYPE_U16_LE;
  format.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR;
  format.n_dimensions = 2;
  format.shape[0] = height_;
  format.shape[1] = width_;
  // Offer the metadata used by PipeWireAO camera sources during allocation.
  // Plain ndarray sources may publish only pixels.
  const auto metadata = [&](std::uint32_t type) {
    return static_cast<spa_pod *>(spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(type), SPA_PARAM_META_size,
        SPA_POD_Int(static_cast<int>(spa_meta_record_size(type)))));
  };
  const spa_pod *params[] = {
      spa_format_ndarray_build(&builder, SPA_PARAM_EnumFormat, &format),
      static_cast<spa_pod *>(spa_pod_builder_add_object(
          &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
          SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 1, 16),
          SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size,
          SPA_POD_Int(static_cast<int>(frame_.size())),
          SPA_PARAM_BUFFERS_dataType,
          SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) |
                                   (1 << SPA_DATA_MemFd)))),
      metadata(SPA_META_Header),
      metadata(SPA_META_AcquisitionIdentity),
      metadata(SPA_META_ExposureTiming),
      metadata(SPA_META_ReferenceTimestamp),
      metadata(SPA_META_OpticalChopping),
      metadata(SPA_META_ElectricalTrigger)};
  constexpr auto flags = static_cast<pw_stream_flags>(
      PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DONT_RECONNECT |
      PW_STREAM_FLAG_NO_CONVERT);
  if (std::ranges::any_of(params,
                          [](const spa_pod *param) { return !param; }) ||
      pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY, flags, params,
                        static_cast<unsigned>(std::size(params))) < 0)
    return "could not connect the PipeWire input stream";
  if (!wait_for(deadline, [&] { return state_ >= PW_STREAM_STATE_PAUSED; }) ||
      !sync(deadline))
    return "PipeWire input port registration timed out";

  const auto sink_node = pw_stream_get_node_id(stream_);
  const auto sink =
      std::ranges::find_if(globals_, [sink_node](const Global &global) {
        return global.node_id == sink_node && !global.output;
      });
  if (sink_node == PW_ID_ANY || sink == globals_.end())
    return "PipeWire input port was not found";
  const auto sink_port = sink->id;
  collect_globals_ = false;
  globals_.clear();

  auto *link_properties = pw_properties_new(
      PW_KEY_LINK_OUTPUT_NODE, std::to_string(source_node).c_str(),
      PW_KEY_LINK_OUTPUT_PORT, std::to_string(source_port_).c_str(),
      PW_KEY_LINK_INPUT_NODE, std::to_string(sink_node).c_str(),
      PW_KEY_LINK_INPUT_PORT, std::to_string(sink_port).c_str(), nullptr);
  if (!link_properties)
    return "could not allocate PipeWire link properties";
  link_ = static_cast<pw_proxy *>(
      pw_core_create_object(core_, "link-factory", PW_TYPE_INTERFACE_Link,
                            PW_VERSION_LINK, &link_properties->dict, 0));
  pw_properties_free(link_properties);
  if (!link_)
    return "could not create PipeWire link";
  pw_proxy_add_listener(link_, &link_proxy_listener_, &link_proxy_callbacks,
                        this);
  pw_link_add_listener(reinterpret_cast<pw_link *>(link_), &link_listener_,
                       &link_callbacks, this);

  if (!wait_for(deadline, [&] {
        return format_ready_ && state_ == PW_STREAM_STATE_STREAMING;
      }))
    return "source did not negotiate the configured U16_LE ndarray format";
  return nullptr;
}

void Capture::set_format(const spa_pod *param) {
  if (!param) {
    if (format_ready_)
      fail("PipeWire source format was cleared");
    return;
  }
  spa_ndarray_info format{};
  if (spa_format_ndarray_parse(param, &format) < 0 ||
      format.element_type != SPA_ELEMENT_TYPE_U16_LE ||
      format.layout != SPA_NDARRAY_LAYOUT_ROW_MAJOR ||
      format.n_dimensions != 2 || format.shape[0] != height_ ||
      format.shape[1] != width_) {
    fail("PipeWire source format does not match the configured U16_LE ndarray");
    return;
  }
  if (timing_) {
    const auto rate = format.rate.denom
                          ? static_cast<double>(format.rate.num) / format.rate.denom
                          : 0.0;
    if (std::abs(rate - timing_->frame_rate_hz) > timing_->frame_rate_hz * 1e-9) {
      fail("PipeWire source frame rate does not match AcquisitionFrameRate");
      return;
    }
  }
  format_ready_ = true;
  pw_thread_loop_signal(loop_, false);
}

void Capture::fail(const char *message) {
  {
    std::lock_guard lock(frame_mutex_);
    if (!failure_.load())
      failure_.store(message);
    have_frame_ = false;
  }
  pw_thread_loop_signal(loop_, false);
}

void Capture::process() {
  auto *buffer = pw_stream_dequeue_buffer(stream_);
  if (!buffer)
    return;
  if (buffer->buffer)
    stage(*buffer->buffer);
  pw_stream_queue_buffer(stream_, buffer);
}

bool Capture::source_frame(const spa_buffer &buffer, std::uint64_t &sequence,
                           std::uint64_t &timestamp) {
  const auto *identity_meta =
      spa_buffer_find_meta(&buffer, SPA_META_AcquisitionIdentity);
  const auto *exposure_meta =
      spa_buffer_find_meta(&buffer, SPA_META_ExposureTiming);
  if (!spa_meta_record_validate(identity_meta, true) ||
      !spa_meta_record_validate(exposure_meta, true))
    return false;
  const auto &identity =
      *static_cast<const spa_meta_acquisition_identity *>(identity_meta->data);
  const auto &exposure =
      *static_cast<const spa_meta_exposure_timing *>(exposure_meta->data);
  if (!identity.generation || !identity.sequence ||
      !(exposure.flags & SPA_META_EXPOSURE_DURATION_VALID) ||
      exposure.duration_nsec != timing_->exposure_ns)
    return false;

  if ((exposure.flags & SPA_META_EXPOSURE_START_VALID) &&
      exposure.clock == SPA_META_CLOCK_REALTIME) {
    if (exposure.start_nsec < 0 || exposure.duration_nsec >=
                                      UINT64_MAX - static_cast<std::uint64_t>(exposure.start_nsec))
      return false;
    timestamp = static_cast<std::uint64_t>(exposure.start_nsec) +
                exposure.duration_nsec;
  } else {
    const auto *reference_meta =
        spa_buffer_find_meta(&buffer, SPA_META_ReferenceTimestamp);
    if (!reference_is_completion_ || !spa_meta_record_validate(reference_meta, true))
      return false;
    const auto &reference =
        *static_cast<const spa_meta_reference_timestamp *>(reference_meta->data);
    if (reference.clock != SPA_META_CLOCK_REALTIME || !reference.timestamp_nsec)
      return false;
    timestamp = reference.timestamp_nsec;
  }

  if (source_identity_.sequence &&
      (identity.generation != source_identity_.generation ||
       std::memcmp(identity.domain, source_identity_.domain, sizeof(identity.domain)) != 0 ||
       identity.sequence <= source_identity_.sequence))
    return false;
  source_identity_ = identity;
  sequence = identity.sequence;
  return true;
}

void Capture::stage(const spa_buffer &buffer) {
  if (!acquiring_.load() || buffer.n_datas != 1 || !buffer.datas)
    return;
  const auto &block = buffer.datas[0];
  const auto *chunk = block.chunk;
  if (!block.data || !chunk || chunk->offset != 0 ||
      chunk->size != frame_.size() || block.maxsize < chunk->size ||
      chunk->flags != 0 ||
      (chunk->stride != 0 && chunk->stride != 2 && chunk->stride != stride_))
    return;
  const auto *header =
      static_cast<const spa_meta_header *>(spa_buffer_find_meta_data(
          &buffer, SPA_META_Header, sizeof(spa_meta_header)));
  if (header && (header->flags &
                 (SPA_META_HEADER_FLAG_CORRUPTED | SPA_META_HEADER_FLAG_GAP)))
    return;

  std::uint64_t sequence = 0, timestamp = 0;
  if (timing_) {
    if (!source_frame(buffer, sequence, timestamp))
      return;
  } else {
    sequence = ++received_;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    timestamp = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
  }

  // A slow reader may lose an image. It never holds a PipeWire buffer.
  std::unique_lock lock(frame_mutex_, std::try_to_lock);
  if (!lock || !acquiring_ || stopped_ || failure_.load())
    return;
  timestamp_ns_ = timestamp;
  std::memcpy(frame_.data(), block.data, frame_.size());
  staged_ = sequence;
  have_frame_ = true;
  lock.unlock();
  frame_ready_.notify_one();
}

bool Capture::set_acquisition(bool enabled) {
  std::lock_guard lock(frame_mutex_);
  if (enabled && (stopped_ || failure_.load()))
    return false;
  acquiring_ = enabled;
  if (!enabled)
    have_frame_ = false;
  return true;
}

bool Capture::acquire(std::uint64_t timeout_ms, void *buffer,
                      std::size_t buffer_size, AcquireFrameResult &result,
                      std::string &error) {
  if (buffer_size < frame_.size()) {
    error = "GenTL buffer is smaller than the configured payload";
    return false;
  }
  std::unique_lock lock(frame_mutex_);
  if (!frame_ready_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                             [&] { return stopped_ || have_frame_; })) {
    result.status = AcquireFrameStatus::kTimeout;
  } else if (stopped_) {
    result.status = AcquireFrameStatus::kStopped;
  } else {
    std::memcpy(buffer, frame_.data(), frame_.size());
    result.status = AcquireFrameStatus::kSuccess;
    result.bytes_filled = frame_.size();
    result.timestamp_ns = timestamp_ns_;
    result.frame_id_increment = timing_ && !delivered_ ? 1 : staged_ - delivered_;
    result.skipped_frames = result.frame_id_increment - 1;
    if (timing_)
      result.frame_id = staged_;
    delivered_ = staged_;
    have_frame_ = false;
  }
  return true;
}

void Capture::stop() {
  {
    std::lock_guard lock(frame_mutex_);
    stopped_ = true;
    acquiring_ = false;
    have_frame_ = false;
  }
  frame_ready_.notify_all();
  if (loop_started_)
    pw_thread_loop_stop(loop_);
  if (link_)
    pw_proxy_destroy(link_);
  if (stream_)
    pw_stream_destroy(stream_);
  if (source_node_)
    pw_proxy_destroy(reinterpret_cast<pw_proxy *>(source_node_));
  if (registry_)
    pw_proxy_destroy(reinterpret_cast<pw_proxy *>(registry_));
  if (core_)
    pw_core_disconnect(core_);
  if (context_)
    pw_context_destroy(context_);
  if (loop_)
    pw_thread_loop_destroy(loop_);

  link_ = nullptr;
  stream_ = nullptr;
  source_node_ = nullptr;
  registry_ = nullptr;
  core_ = nullptr;
  context_ = nullptr;
  loop_ = nullptr;
  loop_started_ = false;
}

} // namespace pipewire_gentl
