#pragma once

#include <DataReader/HDF5Ports.hpp>

#include <halp/audio.hpp>
#include <halp/controls.hpp>
#include <halp/meta.hpp>

#include <functional>
#include <memory>
#include <variant>

namespace r8b
{
class CDSPResampler;
}

namespace DataReader
{
class HDF5_AudioReader : public HDF5ObjectBase
{
public:
  halp_meta(name, "HDF5 Audio Reader")
  halp_meta(c_name, "hdf5_audio")
  halp_meta(category, "Audio/Files")
  halp_meta(author, "ossia score")
  halp_meta(description, "Read HDF5 data as audio with resampling and looping")
  halp_meta(uuid, "a8b4c5d6-e7f8-9012-3456-789abcdef012")

  struct inputs_t
  {
    HDF5FilePort h5;
    HDF5AccessorPort accessor;
    halp::spinbox_f32<"Position", halp::range{0., 1., 0.}> percent;
    halp::spinbox_f32<"Input Sample Rate", halp::range{1., 192000., 44100.}> input_samplerate;
    halp::spinbox_i32<"Channels", halp::range{1, 64, 1}> channels;
    halp::spinbox_i32<"Loop Duration", halp::range{0, 1000000, 0}> loop_duration;
  } inputs;

  struct outputs_t
  {
    halp::variable_audio_bus<"Audio", double> audio;
  } outputs;

  using tick = halp::tick_musical;
  using setup = halp::setup;

  using rows_type = HDF5Rows<double>;

  //! What the resamplers are made for
  struct resampler_config
  {
    double in_rate{};
    double out_rate{};
    //! Largest block they are given
    int frames{};
    int channels{};
    bool operator==(const resampler_config&) const noexcept = default;
  };

  //! One resampler per channel of the data, made on the worker; afterwards
  //! only the processing thread touches it.
  struct resampling
  {
    explicit resampling(const resampler_config& c);
    ~resampling();

    resampler_config config;
    //! Input frames given to a resampler at once
    int max_in{};
    std::vector<std::unique_ptr<r8b::CDSPResampler>> resamplers;
    std::vector<double> scratch;
    //! Per channel, what the resamplers produced and was not played yet
    std::vector<std::vector<double>> fifo;
    int fifo_count{};
  };

  struct read_window
  {
    HDF5SourcePtr source;
    std::size_t row{};
  };
  using message = std::variant<HDF5Open, HDF5Retire, read_window, resampler_config>;

  struct worker_t
  {
    std::function<void(message)> request;
    static std::function<void(HDF5_AudioReader&)> work(message&& m);
  } worker;

  void prepare(halp::setup s)
  {
    setup_info = s;
    if(outputs.audio.request_channels)
      outputs.audio.request_channels(inputs.channels.value);
  }

  void install(std::shared_ptr<const rows_type> r);
  void install(std::shared_ptr<resampling> r);
  //! The window asked for could not be read: asked again after a while
  void window_failed() noexcept;

  void operator()(halp::tick_musical t);

  //! The samples in memory: all of them, or a window
  std::shared_ptr<const rows_type> rows;
  bool window_requested{};
  //! Frames to play before a window is asked for again after a failed read
  int64_t retry_wait{};
  std::shared_ptr<resampling> resampler;
  //! What the resamplers were last asked for
  resampler_config requested{};
  //! Frames played as silence because they were not in memory yet
  int64_t missed{};

private:
  void play_direct(int frames, int start, int effective, bool looping);
  void play_resampled(int frames, int effective, bool looping, float position);
  //! Channel `c` of frames [f, f + count) from memory, silent where they are
  //! not in it; returns how many were not.
  int copy_channel(int64_t f, int count, int c, double* dst);
  //! Frames [f, f + count) to the output channels from `offset`
  int gather(int64_t f, int count, int offset);
  void prefetch(int64_t frame, int lookahead);
  void request_window(int64_t frame);

  halp::setup setup_info;
  //! Where the resamplers read next, in input frames; -1 to start again
  int64_t cursor{-1};
  //! Where the position was at the last tick and, had it followed the input
  //! frames played since the resamplers started, where it would be now
  int64_t last_start{};
  double played_to{};
};
}
