#pragma once

#include <gentl_producer_core/backend.hpp>
#include <pipewire/pipewire.h>
#include <spa/param/ndarray-utils.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>

namespace pipewire_gentl {

/// @brief Required exposure duration and frame rate of a timed source.
struct FixedTiming {
  std::uint64_t exposure_ns;
  double frame_rate_hz;
};

/// @brief Own a PipeWireAO sink and stage the latest frame for GenTL.
class Capture {
public:
  /// @brief Allocate frame staging using the configured device layout.
  /// @param[in] device Descriptor with feed ID and fixed image dimensions.
  /// @param[in] timing Expected source exposure and rate, or std::nullopt for untimed frames.
  Capture(const gentl_producer_core::DeviceDescriptor &device,
          std::optional<FixedTiming> timing);
  /// @brief Stop capture and release the PipeWireAO graph resources.
  ~Capture();

  /// @brief Connect the sink and negotiate its ndarray format.
  /// @param[in] node_name Source node.name.
  /// @param[in] port_name Source output port.name.
  /// @param[out] error Diagnostic on failure.
  /// @return True if the source link is ready.
  bool start(const std::string &node_name, const std::string &port_name,
             std::string &error);
  /// @brief Wake frame waiters and release the link, stream and thread loop.
  void stop();
  /// @brief Gate delivery of new frames through the remote acquisition controls.
  /// @param[in] enabled True to accept frames, false to discard the staged frame.
  /// @return True if the requested state can be applied.
  bool set_acquisition(bool enabled);
  /// @brief Copy the most recently staged frame into a GenTL buffer.
  /// @param[in] timeout_ms Wait interval in milliseconds.
  /// @param[out] buffer Destination for the image data.
  /// @param[in] buffer_size Destination capacity in bytes.
  /// @param[out] result Frame metadata, timeout status or stopped status.
  /// @param[out] error Diagnostic on failure.
  /// @return True if result reports a frame, timeout or stop. False if the
  ///         destination is too small.
  bool acquire(std::uint64_t timeout_ms, void *buffer, std::size_t buffer_size,
               gentl_producer_core::AcquireFrameResult &result,
               std::string &error);

private:
  struct Global {
    std::uint32_t id;
    std::uint32_t node_id;
    std::string name;
    bool output;
  };

  const char *connect(const std::string &node_name,
                      const std::string &port_name);
  bool wait_for(const timespec &deadline, auto ready);
  bool sync(const timespec &deadline);
  void fail(const char *message);
  void set_format(const spa_pod *param);
  void process();
  void stage(const spa_buffer &buffer);
  bool source_frame(const spa_buffer &buffer, std::uint64_t &sequence,
                    std::uint64_t &timestamp);

  const std::string name_;
  const unsigned width_;
  const unsigned height_;
  const int stride_;
  const std::optional<FixedTiming> timing_;
  std::vector<std::byte> frame_;

  pw_thread_loop *loop_ = nullptr;
  pw_context *context_ = nullptr;
  pw_core *core_ = nullptr;
  pw_registry *registry_ = nullptr;
  pw_stream *stream_ = nullptr;
  pw_node *source_node_ = nullptr;
  pw_proxy *link_ = nullptr;
  spa_hook core_listener_{}, registry_listener_{}, stream_listener_{};
  spa_hook link_proxy_listener_{}, link_listener_{};
  spa_hook source_node_listener_{};
  bool loop_started_ = false;

  // Graph negotiation is serialized by the PipeWire thread loop.
  std::vector<Global> globals_;
  pw_stream_state state_ = PW_STREAM_STATE_UNCONNECTED;
  int done_seq_ = 0;
  std::uint32_t source_port_ = PW_ID_ANY;
  bool collect_globals_ = true;
  bool format_ready_ = false;
  bool reference_is_completion_ = false;
  spa_meta_acquisition_identity source_identity_{};

  std::atomic<const char *> failure_{nullptr};
  std::atomic<bool> acquiring_{false};
  std::mutex frame_mutex_;
  std::condition_variable frame_ready_;
  bool stopped_ = false;
  bool have_frame_ = false;
  std::uint64_t received_ = 0;
  std::uint64_t staged_ = 0;
  std::uint64_t delivered_ = 0;
  std::uint64_t timestamp_ns_ = 0;
};

} // namespace pipewire_gentl
