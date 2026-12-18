#include "HDF5Texture.hpp"

#include <ossia/math/safe_math.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace DataReader
{
namespace
{
bool readableImage(const HDF5Source& src) noexcept
{
  return src.dims.size() == 4 && (src.dims[3] == 3 || src.dims[3] == 4)
         && src.dims[1] > 0 && src.dims[2] > 0 && src.dims[1] * src.dims[2] < (1u << 28);
}

//! A value of 0 to 1 as a byte. Not a number (missing data) is 0; the
//! infinities are the ends.
unsigned char toByte(float v) noexcept
{
  if(!ossia::safe_isfinite(v))
    return ossia::safe_isinf(v) && !std::signbit(v) ? 255 : 0;
  return (unsigned char)(255.f * std::clamp(v, 0.f, 1.f));
}

//! Frame `index` of the dataset into f's pixels
bool read(HDF5_TextureReader::frame& f, int64_t index) noexcept
{
  const auto& src = *f.source;
  if(!readHDF5Rows(src, std::size_t(index), 1, f.values.data()))
    return false;

  const int channels = int(src.dims[3]);
  const std::size_t pixels = std::size_t(f.width) * f.height;
  const float* in = f.values.data();
  unsigned char* out = f.bytes.data();
  for(std::size_t p = 0; p < pixels; p++, in += channels, out += 4)
  {
    for(int c = 0; c < 3; c++)
      out[c] = toByte(in[c]);
    out[3] = channels == 4 ? toByte(in[3]) : 255;
  }
  return true;
}
}

std::function<void(HDF5_TextureReader&)> HDF5_TextureReader::worker_t::work(message&& m)
{
  return std::visit(
      [](auto&& msg) -> std::function<void(HDF5_TextureReader&)> {
    using msg_type = std::remove_cvref_t<decltype(msg)>;
    if constexpr(std::is_same_v<msg_type, HDF5Retire>)
    {
      return {};
    }
    else if constexpr(std::is_same_v<msg_type, HDF5Open>)
    {
      opened o;
      auto src = openHDF5Source(
          msg.paths.paths->filename, msg.paths.paths->accessor, msg.generation);
      msg.paths.done();
      if(src && readableImage(*src))
      {
        const int height = int(src->dims[1]);
        const int width = int(src->dims[2]);
        for(auto& f : o.frames)
        {
          f = std::make_shared<frame>();
          f->source = src;
          f->width = width;
          f->height = height;
          f->bytes = halp::rgba_texture::allocate(width, height);
          f->values.resize(src->columns());
        }
        o.source = std::move(src);
      }
      return [gen = msg.generation, o = std::move(o)](HDF5_TextureReader& self) mutable {
        if(gen == self.generation)
        {
          self.install(std::move(o));
        }
        else
        {
          for(auto& f : o.frames)
            self.retire(std::move(f));
          self.retire(std::move(o.source));
        }
      };
    }
    else
    {
      auto f = std::move(msg.target);
      if(!read(*f, msg.index))
        f->index = -1;
      else
        f->index = msg.index;
      return [f = std::move(f), index = msg.index](HDF5_TextureReader& self) mutable {
        self.frame_read(std::move(f), index);
      };
    }
  }, std::move(m));
}

void HDF5_TextureReader::release(frame_ptr& f)
{
  if(!f)
    return;
  if(source && f->source == source)
    free_frames.push_back(std::move(f));
  else
    retire(std::move(f));
  f.reset();
}

void HDF5_TextureReader::install(opened o)
{
  // The frame shown stays until one of the new dataset replaces it: the
  // texture still points to it.
  for(auto& f : free_frames)
    retire(std::move(f));
  for(auto& f : ready_frames)
    retire(std::move(f));
  free_frames.clear();
  ready_frames.clear();
  reading.clear();
  retire(std::move(source));

  source = std::move(o.source);
  if(source)
    for(auto& f : o.frames)
      free_frames.push_back(std::move(f));
  failed = -1;
  last_wanted = -1;
  direction = 1;
}

void HDF5_TextureReader::frame_read(frame_ptr f, int64_t index)
{
  // A frame of a dataset opened before: `reading` holds the indices asked of
  // the current one only.
  if(!source || f->source != source)
  {
    retire(std::move(f));
    return;
  }
  if(auto it = std::find(reading.begin(), reading.end(), index); it != reading.end())
    reading.erase(it);

  if(f->index < 0)
  {
    failed = index;
    free_frames.push_back(std::move(f));
    return;
  }
  ready_frames.push_back(std::move(f));
}

bool HDF5_TextureReader::request(int64_t index)
{
  if(index == failed || free_frames.empty() || !worker.request)
    return false;
  if(shown && shown->source == source && shown->index == index)
    return false;
  if(std::find(reading.begin(), reading.end(), index) != reading.end())
    return false;
  for(auto& f : ready_frames)
    if(f->index == index)
      return false;

  auto f = std::move(free_frames.back());
  free_frames.pop_back();
  reading.push_back(index);
  worker.request(read_frame{std::move(f), index});
  return true;
}

void HDF5_TextureReader::operator()()
{
  flush_reload();

  if(!source)
    return;

  const int64_t n_frames = int64_t(source->rows());
  const auto wanted = int64_t(std::clamp(inputs.percent * (n_frames - 1.), 0., n_frames - 1.));
  if(last_wanted >= 0 && wanted != last_wanted)
    direction = wanted > last_wanted ? 1 : -1;
  last_wanted = wanted;
  const int64_t next = wanted + direction;

  // The ready frame closest to the one wanted, if closer than the one shown
  int64_t best_dist = shown && shown->source == source ? std::abs(shown->index - wanted)
                                                         : INT64_MAX;
  std::size_t best = ready_frames.size();
  for(std::size_t i = 0; i < ready_frames.size(); i++)
  {
    const int64_t d = std::abs(ready_frames[i]->index - wanted);
    if(d < best_dist)
    {
      best_dist = d;
      best = i;
    }
  }
  if(best < ready_frames.size())
  {
    frame_ptr f = std::move(ready_frames[best]);
    ready_frames.erase(ready_frames.begin() + best);
    release(shown);
    shown = std::move(f);
    outputs.image.texture.update(shown->bytes.data(), shown->width, shown->height);
  }

  // Frames read ahead that the playback left behind
  for(std::size_t i = 0; i < ready_frames.size();)
  {
    if(ready_frames[i]->index != wanted && ready_frames[i]->index != next)
    {
      frame_ptr f = std::move(ready_frames[i]);
      ready_frames.erase(ready_frames.begin() + i);
      release(f);
    }
    else
    {
      i++;
    }
  }

  request(wanted);
  if(next >= 0 && next < n_frames)
    request(next);
}
}
