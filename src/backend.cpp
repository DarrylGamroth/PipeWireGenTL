#include "capture.hpp"
#include "xml.hpp"

#include <gentl_producer_core/producer.hpp>

#include <bit>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace pipewire_gentl {
namespace {

using namespace gentl_producer_core;

constexpr std::uint32_t mono16 = 0x01100007; // PFNC Mono16
constexpr std::string_view version = "0.1.0";
constexpr char model[] = "PipeWire Virtual Camera";
constexpr char vendor[] = "PipeWireGenTL";

struct Device {
  DeviceDescriptor descriptor;
  std::string node_name;
  std::string port_name;
  std::optional<FixedTiming> timing;
  std::mutex mutex;
  std::shared_ptr<Capture> capture;
};

bool parse_dimension(std::string_view text, unsigned &dimension) {
  const auto *end = text.data() + text.size();
  const auto [ptr, error] = std::from_chars(text.data(), end, dimension);
  return error == std::errc{} && ptr == end && dimension != 0;
}

bool parse_positive(std::string_view text, double &value) {
  const auto *end = text.data() + text.size();
  const auto [ptr, error] = std::from_chars(text.data(), end, value);
  return error == std::errc{} && ptr == end && std::isfinite(value) && value > 0;
}

/// @brief GenTL backend for PipeWireAO.
class Backend final : public CopyBackend {
public:
  /// @brief Release the backend's PipeWireAO resources.
  ~Backend() override {
    devices_.clear();
    if (initialized_)
      pw_deinit();
  }

  /// @brief Get the producer and interface identity.
  /// @return Reference valid for the lifetime of the backend.
  const BackendInfo &info() const override { return info_; }

  /// @brief Read PIPEWIRE_GENTL_CONFIG and initialize PipeWireAO when feeds are configured.
  /// @param[out] error Diagnostic on failure.
  /// @return True if configuration is valid or no configuration path is set.
  bool initialize(std::string *error) override {
    const char *path = std::getenv("PIPEWIRE_GENTL_CONFIG");
    if (!path || !*path)
      return true;

    std::ifstream file(path);
    if (!file) {
      *error = "cannot open PIPEWIRE_GENTL_CONFIG: " + std::string(path);
      return false;
    }

    std::vector<std::unique_ptr<Device>> devices;
    std::unordered_set<std::string> ids;
    std::size_t line_number = 0;
    for (std::string line; std::getline(file, line);) {
      ++line_number;
      const auto comment = line.find('#');
      if (comment != std::string::npos)
        line.resize(comment);
      std::istringstream row(line);
      std::string id;
      if (!(row >> id))
        continue;

      auto device = std::make_unique<Device>();
      std::string width, height;
      unsigned w = 0, h = 0;
      if (!(row >> device->node_name >> device->port_name >> width >> height) ||
          id.size() >= 64 ||
          id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTU"
                               "VWXYZ0123456789_.-") != std::string::npos ||
          !parse_dimension(width, w) || !parse_dimension(height, h) ||
          w > static_cast<unsigned>(INT_MAX) / 2 / h ||
          devices.size() >= INT_MAX || !ids.insert(id).second) {
        *error = std::string(path) + ":" + std::to_string(line_number) +
                 ": expected a unique DeviceID, node.name, port.name, Width "
                 "and Height";
        return false;
      }
      if (std::string exposure; row >> exposure) {
        std::string rate, extra;
        double exposure_us = 0, frame_rate_hz = 0;
        const auto valid = (row >> rate) && !(row >> extra) &&
                           parse_positive(exposure, exposure_us) &&
                           parse_positive(rate, frame_rate_hz);
        const auto exposure_ns = std::round(exposure_us * 1'000);
        if (!valid || exposure_ns < 1 || exposure_ns >= 0x1p63 ||
            std::abs(exposure_ns / 1'000 - exposure_us) > 1e-9 ||
            exposure_ns * frame_rate_hz > 1'000'000'000.0 + 1e-6) {
          *error = std::string(path) + ":" + std::to_string(line_number) +
                   ": expected ExposureTime in microseconds and "
                   "AcquisitionFrameRate in hertz, with exposure no longer "
                   "than the frame period";
          return false;
        }
        device->timing = {static_cast<std::uint64_t>(exposure_ns), frame_rate_hz};
      }
      device->descriptor = {.index = static_cast<int>(devices.size()),
                            .id = id,
                            .vendor = vendor,
                            .model = model,
                            .serial_number = id,
                            .width = w,
                            .height = h,
                            .payload_size_bytes = std::size_t{w} * h * 2};
      devices.push_back(std::move(device));
    }
    if (!file.eof() || file.bad()) {
      *error = "cannot read PIPEWIRE_GENTL_CONFIG: " + std::string(path);
      return false;
    }

    if (!devices.empty()) {
      pw_init(nullptr, nullptr);
      initialized_ = true;
    }
    devices_ = std::move(devices);
    return true;
  }

  /// @brief Enumerate the cameras available to this backend.
  /// @return Current device descriptors.
  std::vector<DeviceDescriptor> enumerate_devices(std::string *) override {
    std::vector<DeviceDescriptor> descriptions;
    descriptions.reserve(devices_.size());
    for (const auto &device : devices_)
      descriptions.push_back(device->descriptor);
    return descriptions;
  }

  /// @brief Report the current camera image layout and buffer requirements.
  /// @param[in] device Descriptor identifying the camera.
  /// @param[out] description Current image layout and payload metadata.
  /// @return True if a valid description was obtained.
  bool get_stream_description(const DeviceDescriptor &device,
                              StreamDescription *description,
                              std::string *) override {
    *description = {.width = device.width,
                    .height = device.height,
                    .payload_size_bytes = device.payload_size_bytes,
                    .pixel_format = mono16,
                    .pixel_size_bits = 16};
    return true;
  }

  /// @brief Expose the camera registers and embedded GenApi XML.
  /// @param[in] d Descriptor identifying the configured feed.
  /// @return An owned remote port model, or nullptr if the device is unavailable.
  std::unique_ptr<PortModel>
  make_remote_port_model(const DeviceDescriptor &d) override {
    auto &device = *devices_.at(static_cast<std::size_t>(d.index));
    std::vector<PortModel::RegisterRegion> registers;
    registers.push_back(
        string_register(0, 64, [value = d.vendor] { return value; }));
    registers.push_back(
        string_register(64, 64, [value = d.model] { return value; }));
    registers.push_back(
        string_register(128, 64, [value = d.serial_number] { return value; }));
    registers.push_back(
        integer_register(192, [value = d.width] { return value; }));
    registers.push_back(
        integer_register(200, [value = d.height] { return value; }));
    registers.push_back(integer_register(
        208, [value = d.payload_size_bytes] { return value; }));
    registers.push_back(integer_register(216, [] { return mono16; }));
    registers.push_back(integer_register(224, [] { return 2; })); // Continuous
    registers.push_back(integer_register(
        232, [] { return 0; },
        [&device](auto value) { return command(device, value, true); }));
    registers.push_back(integer_register(
        240, [] { return 0; },
        [&device](auto value) { return command(device, value, false); }));
    registers.push_back(integer_register(
        248, [enabled = device.timing.has_value()] { return enabled; }));
    if (device.timing) {
      const auto exposure_us = static_cast<double>(device.timing->exposure_ns) / 1'000;
      registers.push_back(integer_register(
          256, [exposure_us] { return std::bit_cast<std::uint64_t>(exposure_us); }));
      registers.push_back(integer_register(
          264, [rate = device.timing->frame_rate_hz] {
            return std::bit_cast<std::uint64_t>(rate);
          }));
    }
    return make_embedded_xml_port(
        make_descriptor(d.id, d.vendor, d.model, "Custom", "RemoteDevice",
                        "Device", std::string(version), true),
        "pipewire-remote.xml", remote_xml, std::move(registers));
  }

  /// @brief Connect the sink to its source and negotiate the configured image format.
  /// @param[in] d Descriptor identifying the configured feed.
  /// @param[out] error Diagnostic on failure.
  /// @return True if the feed is ready for acquisition.
  bool start_stream(const DeviceDescriptor &d, std::string *error) override {
    auto &device = *devices_.at(static_cast<std::size_t>(d.index));
    try {
      auto capture = std::make_shared<Capture>(d, device.timing);
      if (!capture->start(device.node_name, device.port_name, *error))
        return false;
      std::lock_guard lock(device.mutex);
      device.capture = std::move(capture);
      return true;
    } catch (const std::exception &exception) {
      *error = exception.what();
      return false;
    }
  }

  /// @brief Disconnect a PipeWireAO sink and wake pending waits.
  /// @param[in] d Descriptor identifying the configured feed.
  /// @return True after any active sink is stopped.
  bool stop_stream(const DeviceDescriptor &d, std::string *) override {
    auto &device = *devices_.at(static_cast<std::size_t>(d.index));
    std::shared_ptr<Capture> capture;
    {
      std::lock_guard lock(device.mutex);
      capture = std::exchange(device.capture, nullptr);
    }
    if (capture)
      capture->stop();
    return true;
  }

  /// @brief Wait for a frame and copy it to a GenTL buffer.
  /// @param[in] d Descriptor identifying the configured feed.
  /// @param[in] timeout_ms Wait interval in milliseconds.
  /// @param[out] buffer Writable destination for the frame.
  /// @param[in] size Destination capacity in bytes.
  /// @param[out] result Frame data and completion status.
  /// @param[out] error Diagnostic on failure.
  /// @return True for frame delivery, timeout or a stopped stream. False on an operational
  ///   error.
  bool acquire_frame(const DeviceDescriptor &d, std::uint64_t timeout_ms,
                     void *buffer, std::size_t size, AcquireFrameResult *result,
                     std::string *error) override {
    auto &device = *devices_.at(static_cast<std::size_t>(d.index));
    std::shared_ptr<Capture> capture;
    {
      std::lock_guard lock(device.mutex);
      capture = device.capture;
    }
    if (capture)
      return capture->acquire(timeout_ms, buffer, size, *result, *error);
    result->status = AcquireFrameStatus::kStopped;
    return true;
  }

  /// @brief Check whether a remote-register write requires an idle stream.
  /// @return False because the writable registers are acquisition commands.
  bool remote_write_requires_idle(std::uint64_t, std::size_t) const override {
    return false;
  }
  /// @brief Get feature names to invalidate after a remote-register write.
  /// @return An empty list.
  std::vector<std::string>
  remote_invalidated_features(std::uint64_t, std::size_t) const override {
    return {};
  }
  /// @brief Get the invalidations associated with acquisition state changes.
  /// @return An empty list.
  std::vector<std::string> acquisition_invalidated_features() const override {
    return {};
  }

private:
  static GenTL::GC_ERROR command(Device &device, std::uint64_t value,
                                 bool enabled) {
    if (value != 1)
      return GenTL::GC_ERR_INVALID_VALUE;
    std::lock_guard lock(device.mutex);
    if (!device.capture)
      return enabled ? GenTL::GC_ERR_NOT_AVAILABLE : GenTL::GC_ERR_SUCCESS;
    return device.capture->set_acquisition(enabled)
               ? GenTL::GC_ERR_SUCCESS
               : GenTL::GC_ERR_NOT_AVAILABLE;
  }

  const BackendInfo info_{.system_id = "PipeWireGenTL",
                          .system_vendor = vendor,
                          .system_model = "PipeWire GenTL",
                          .system_display_name = "PipeWire GenTL",
                          .interface_id = "PipeWireAO",
                          .interface_display_name = "PipeWireAO",
                          .tl_type = "Custom"};
  std::vector<std::unique_ptr<Device>> devices_;
  bool initialized_ = false;
};

} // namespace
} // namespace pipewire_gentl

namespace gentl_producer_core::runtime {

/// @file

/// @brief Supply the backend factory and module XML to the shared runtime.
/// @return The producer definition, valid while the CTI is loaded.
const ProducerDefinition<RuntimeBackend> &producer_definition() {
  using namespace pipewire_gentl;
  static const ProducerDefinition<RuntimeBackend> definition{
      version,
      "PipeWireGenTL.cti",
      {"pipewire-tl.xml", tl_xml},
      {"pipewire-interface.xml", interface_xml},
      {"pipewire-device.xml", device_xml},
      {"pipewire-stream.xml", stream_xml},
      []() -> std::unique_ptr<CopyBackend> {
        return std::make_unique<Backend>();
      }};
  return definition;
}

} // namespace gentl_producer_core::runtime
