#include "HDF5Audio.hpp"

#include <CDSPResampler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace DataReader
{
namespace
{
// Playback goes forward: a window keeps little before the play position
constexpr double audio_window_before = 0.125;
constexpr int max_channels = 64;

//! The channels of the data that are played: a dataset of one dimension is
//! mono, copied to every output channel.
int data_channels(const HDF5_AudioReader::rows_type& r, int out_channels) noexcept
{
  if(r.source->dims.size() < 2)
    return 1;
  return std::clamp(int(r.columns), 0, std::min(out_channels, max_channels));
}
}

HDF5_AudioReader::resampling::resampling(const resampler_config& c)
    : config{c}
    , max_in{int(std::ceil(c.frames * c.in_rate / c.out_rate)) + 1}
{
  resamplers.reserve(c.channels);
  for(int i = 0; i < c.channels; i++)
    resamplers.push_back(std::make_unique<r8b::CDSPResampler>(
        c.in_rate, c.out_rate, max_in, 2.0, 136.45, r8b::fprMinPhase));
  scratch.resize(max_in);

  const int capacity
      = c.frames + (resamplers.empty() ? 0 : resamplers[0]->getMaxOutLen(max_in));
  fifo.resize(c.channels);
  for(auto& f : fifo)
    f.resize(capacity);
}

HDF5_AudioReader::resampling::~resampling() = default;

std::function<void(HDF5_AudioReader&)> HDF5_AudioReader::worker_t::work(message&& m)
{
  return std::visit(
      [](auto&& msg) -> std::function<void(HDF5_AudioReader&)> {
    using msg_type = std::remove_cvref_t<decltype(msg)>;
    if constexpr(std::is_same_v<msg_type, HDF5Retire>)
    {
      return {};
    }
    else if constexpr(std::is_same_v<msg_type, resampler_config>)
    {
      auto r = std::make_shared<resampling>(msg);
      return [r = std::move(r)](HDF5_AudioReader& self) mutable {
        if(r->config == self.requested)
          self.install(std::move(r));
        else
          self.retire(std::move(r));
      };
    }
    else if constexpr(std::is_same_v<msg_type, HDF5Open>)
    {
      std::shared_ptr<const rows_type> rows;
      auto src = openHDF5Source(
          msg.paths.paths->filename, msg.paths.paths->accessor, msg.generation);
      msg.paths.done();
      if(src && src->dims.size() <= 2)
      {
        auto [first, count] = hdf5Window(*src, 0, sizeof(double), audio_window_before);
        rows = readHDF5Rows<double>(src, first, count);
      }
      return [gen = msg.generation, rows = std::move(rows)](HDF5_AudioReader& self) mutable {
        if(gen == self.generation)
          self.install(std::move(rows));
        else
          self.retire(std::move(rows));
      };
    }
    else
    {
      auto [first, count] = hdf5Window(*msg.source, msg.row, sizeof(double), audio_window_before);
      std::shared_ptr<const rows_type> rows = readHDF5Rows<double>(msg.source, first, count);
      return [src = std::move(msg.source), rows = std::move(rows)](HDF5_AudioReader& self) mutable {
        // Results for a dataset opened since are dropped: the request in
        // flight, if any, is the new dataset's.
        if(self.rows && self.rows->source == src)
        {
          if(rows)
            self.install(std::move(rows));
          else
            self.window_failed();
        }
        else
        {
          self.retire(std::move(rows));
        }
        self.retire(std::move(src));
      };
    }
  }, std::move(m));
}

void HDF5_AudioReader::install(std::shared_ptr<const rows_type> r)
{
  if(!r || !rows || r->source != rows->source)
    cursor = -1;
  window_requested = false;
  std::swap(rows, r);
  retire(std::move(r));
}

void HDF5_AudioReader::install(std::shared_ptr<resampling> r)
{
  cursor = -1;
  std::swap(resampler, r);
  retire(std::move(r));
}

void HDF5_AudioReader::window_failed() noexcept
{
  window_requested = false;
  retry_wait = hdf5_window_retry_frames;
}

void HDF5_AudioReader::request_window(int64_t frame)
{
  if(window_requested || retry_wait > 0 || !worker.request)
    return;
  window_requested = true;
  worker.request(read_window{rows->source, std::size_t(std::max<int64_t>(frame, 0))});
}

int HDF5_AudioReader::copy_channel(int64_t f, int count, int c, double* dst)
{
  const auto& r = *rows;

  // The frames of [f, f + count) that are in memory. Only the rows of the
  // window are addressed: f may be far from it.
  const int64_t lo = std::clamp<int64_t>(int64_t(r.first) - f, 0, count);
  const int64_t hi = std::clamp<int64_t>(int64_t(r.first + r.count) - f, lo, count);
  std::fill(dst, dst + lo, 0.);
  if(hi > lo)
  {
    const auto row = std::size_t(f + lo - int64_t(r.first));
    const double* src = r.data.data() + c;
    for(int64_t i = lo; i < hi; i++)
      dst[i] = src[(row + std::size_t(i - lo)) * r.columns];
  }
  std::fill(dst + hi, dst + count, 0.);
  return int(count - (hi - lo));
}

int HDF5_AudioReader::gather(int64_t f, int count, int offset)
{
  if(count <= 0)
    return 0;
  const int n_ch = data_channels(*rows, outputs.audio.channels);
  int missing = 0;
  for(int c = 0; c < n_ch; c++)
    missing = copy_channel(f, count, c, outputs.audio.samples[c] + offset);
  if(missing > 0)
  {
    missed += missing;
    request_window(f);
  }
  return count;
}

void HDF5_AudioReader::prefetch(int64_t frame, int lookahead)
{
  const auto& r = *rows;
  if(r.whole())
    return;
  // Ask for the next window before leaving this one
  const int64_t end = int64_t(r.first + r.count);
  const int64_t margin = int64_t(r.count / 4);
  if(frame < int64_t(r.first)
     || (end < int64_t(r.source->rows()) && frame + lookahead + margin >= end))
    request_window(frame);
}

void HDF5_AudioReader::play_direct(int frames, int start, int effective, bool looping)
{
  prefetch(start, frames);

  int done = gather(start, std::min(frames, effective - start), 0);
  const int n_ch = data_channels(*rows, outputs.audio.channels);
  if(looping && done < frames)
  {
    // One cycle from memory, then the block repeats it: output frame i plays
    // the frame of the loop that i - effective played.
    done += gather(0, std::min(frames - done, start), done);
    for(int c = 0; c < n_ch; c++)
    {
      double* out = outputs.audio.samples[c];
      for(int i = done; i < frames; i++)
        out[i] = out[i - effective];
    }
    return;
  }

  for(int c = 0; c < n_ch; c++)
    std::fill(outputs.audio.samples[c] + done, outputs.audio.samples[c] + frames, 0.);
}

void HDF5_AudioReader::play_resampled(
    int frames, int effective, bool looping, float position)
{
  auto& rs = *resampler;
  const int n_ch = data_channels(*rows, outputs.audio.channels);
  const int n_in = int(std::ceil(frames * rs.config.in_rate / rs.config.out_rate));

  int start{};
  if(looping)
  {
    start = int(position * effective) % effective;
  }
  else
  {
    const int res = effective - n_in;
    if(res < 0)
    {
      for(int c = 0; c < n_ch; c++)
        std::fill_n(outputs.audio.samples[c], frames, 0.);
      return;
    }
    start = std::clamp(int(position * res), 0, res);
  }

  // The resamplers go on from where they are as long as the position follows
  // the input frames played; they start again from it otherwise.
  // A jump of the position is one at once; a position at another speed than
  // the data moves away from what plays, heard past about 20 ms.
  const double step = frames * rs.config.in_rate / rs.config.out_rate;
  if(cursor >= 0)
  {
    const auto distance = [&](double from) {
      const double d = std::abs(start - from);
      return looping ? std::abs(d - effective * std::round(d / effective)) : d;
    };
    if(distance(last_start + step) > n_in / 2)
    {
      cursor = -1;
    }
    else if(distance(played_to) > std::max(2. * n_in, rs.config.in_rate * 0.02))
    {
      // Back to it by the frames read next, the resamplers going on: started
      // again, they would give silence first
      cursor += std::llround(start - played_to);
      if(looping)
        cursor = (cursor % effective + effective) % effective;
      else
        cursor = std::max<int64_t>(cursor, 0);
      played_to = start;
    }
  }
  if(cursor < 0)
  {
    for(auto& r : rs.resamplers)
      r->clear();
    rs.fifo_count = 0;
    cursor = start;
    played_to = start;
  }
  last_start = start;
  played_to += step;
  if(looping)
    played_to = std::fmod(played_to, double(effective));
  prefetch(cursor, rs.max_in);

  // Bounded: after a jump the resamplers take a few blocks of input before
  // they give any output.
  const int capacity = rs.fifo.empty() ? 0 : int(rs.fifo[0].size());
  double* const scratch = rs.scratch.data();
  for(int iter = 0; rs.fifo_count < frames && iter < 16; iter++)
  {
    const int chunk = rs.max_in;
    int produced = 0;
    for(int c = 0; c < n_ch; c++)
    {
      // The next input frames of this channel, wrapping in the loop, silent
      // past the end
      int done = 0;
      int64_t f = cursor;
      while(done < chunk)
      {
        if(f >= effective)
        {
          if(!looping)
          {
            std::fill(scratch + done, scratch + chunk, 0.);
            break;
          }
          f = 0;
        }
        const int n = int(std::min<int64_t>(chunk - done, effective - f));
        if(const int missing = copy_channel(f, n, c, scratch + done); missing > 0 && c == 0)
        {
          missed += missing;
          request_window(f);
        }
        done += n;
        f += n;
      }

      double* op{};
      const int n = rs.resamplers[c]->process(scratch, chunk, op);
      produced = std::min(n, capacity - rs.fifo_count);
      std::copy_n(op, produced, rs.fifo[c].data() + rs.fifo_count);
    }
    rs.fifo_count += produced;
    cursor += chunk;
    if(looping)
      cursor %= effective;
  }

  const int played = std::min(frames, rs.fifo_count);
  for(int c = 0; c < n_ch; c++)
  {
    double* out = outputs.audio.samples[c];
    auto& fifo = rs.fifo[c];
    std::copy_n(fifo.data(), played, out);
    std::fill(out + played, out + frames, 0.);
    std::memmove(fifo.data(), fifo.data() + played, (rs.fifo_count - played) * sizeof(double));
  }
  rs.fifo_count -= played;
}

void HDF5_AudioReader::operator()(halp::tick_musical t)
{
  flush_reload();

  const int frames = t.frames;

  const int requested_channels = inputs.channels.value;
  if(outputs.audio.channels != requested_channels)
  {
    if(outputs.audio.request_channels)
      outputs.audio.request_channels(requested_channels);
    return;
  }

  const auto silence = [&] {
    for(int c = 0; c < outputs.audio.channels; c++)
      std::fill_n(outputs.audio.samples[c], frames, 0.);
  };

  retry_wait = std::max<int64_t>(retry_wait - std::max(frames, 0), 0);

  const rows_type* r = rows.get();
  if(!r || frames <= 0 || setup_info.rate <= 0.)
  {
    silence();
    return;
  }

  const int n_frames = int(std::min<std::size_t>(r->source->rows(), INT32_MAX));
  const int n_ch = data_channels(*r, outputs.audio.channels);

  const bool looping
      = inputs.loop_duration.value > 0 && inputs.loop_duration.value < n_frames;
  const int effective = looping ? inputs.loop_duration.value : n_frames;
  const float position = inputs.percent.value;

  const double in_rate = inputs.input_samplerate.value;
  if(std::abs(in_rate - setup_info.rate) > 1.0)
  {
    const resampler_config want{
        in_rate, setup_info.rate, std::max(setup_info.frames, frames), n_ch};
    if(!resampler || resampler->config != want)
    {
      // Made on the worker; silence until then
      if(requested != want && worker.request)
      {
        requested = want;
        worker.request(want);
      }
      silence();
      return;
    }
    play_resampled(frames, effective, looping, position);
  }
  else
  {
    if(resampler)
    {
      requested = {};
      retire(std::exchange(resampler, nullptr));
    }

    int start{};
    if(looping)
    {
      start = int(position * effective) % effective;
    }
    else
    {
      const int res = effective - frames;
      if(res < 0)
      {
        silence();
        return;
      }
      start = std::clamp(int(position * res), 0, res);
    }

    play_direct(frames, start, effective, looping);
  }

  // A dataset of one dimension is mono: copied to every output channel.
  // Channels the data does not have are silent.
  if(r->source->dims.size() < 2)
  {
    for(int c = 1; c < outputs.audio.channels; c++)
      std::copy_n(outputs.audio.samples[0], frames, outputs.audio.samples[c]);
  }
  else
  {
    for(int c = n_ch; c < outputs.audio.channels; c++)
      std::fill_n(outputs.audio.samples[c], frames, 0.);
  }
}
}
