#include "HDF5DataReader.hpp"

#include <algorithm>

namespace DataReader
{
namespace
{
// A window keeps as many rows before the current one as after it: the
// percentage may go either way.
constexpr double window_before = 0.5;

bool readable(const HDF5Source& src) noexcept
{
  return src.dims.size() == 1 || src.dims.size() == 2;
}
}

std::function<void(HDF5_Reader1D&)> HDF5_Reader1D::worker_t::work(message&& m)
{
  return std::visit(
      [](auto&& msg) -> std::function<void(HDF5_Reader1D&)> {
    using msg_type = std::remove_cvref_t<decltype(msg)>;
    if constexpr(std::is_same_v<msg_type, HDF5Retire>)
    {
      return {};
    }
    else if constexpr(std::is_same_v<msg_type, HDF5Open>)
    {
      std::shared_ptr<const rows_type> rows;
      auto src = openHDF5Source(
          msg.paths.paths->filename, msg.paths.paths->accessor, msg.generation);
      msg.paths.done();
      if(src && readable(*src))
      {
        auto [first, count] = hdf5Window(*src, 0, sizeof(float), window_before);
        rows = readHDF5Rows<float>(src, first, count);
      }
      return [gen = msg.generation, rows = std::move(rows)](HDF5_Reader1D& self) mutable {
        if(gen == self.generation)
          self.install(std::move(rows));
        else
          self.retire(std::move(rows));
      };
    }
    else
    {
      auto [first, count] = hdf5Window(*msg.source, msg.row, sizeof(float), window_before);
      std::shared_ptr<const rows_type> rows = readHDF5Rows<float>(msg.source, first, count);
      return [src = std::move(msg.source), rows = std::move(rows)](HDF5_Reader1D& self) mutable {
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

void HDF5_Reader1D::install(std::shared_ptr<const rows_type> r)
{
  window_requested = false;
  std::swap(rows, r);
  retire(std::move(r));
}

void HDF5_Reader1D::window_failed() noexcept
{
  window_requested = false;
  retry_wait = hdf5_window_retry_frames;
}

void HDF5_Reader1D::operator()(halp::tick_musical t)
{
  flush_reload();

  retry_wait = std::max<int64_t>(retry_wait - std::max(t.frames, 0), 0);

  const rows_type* r = rows.get();
  if(!r)
    return;

  // Time is the first index; we work proportionally
  const std::size_t n_rows = r->source->rows();
  const float p = std::clamp(inputs.percent.value, 0.f, 1.f);
  const std::size_t idx = std::size_t(p * n_rows) % n_rows;

  if(!r->whole() && !window_requested && retry_wait == 0)
  {
    // Ask for the next window before leaving this one
    const std::size_t margin = r->count / 4;
    const bool near_start = r->first > 0 && idx < r->first + margin;
    const bool near_end
        = r->first + r->count < n_rows && idx + margin >= r->first + r->count;
    if((near_start || near_end || !r->contains(idx)) && worker.request)
    {
      window_requested = true;
      worker.request(read_window{r->source, idx});
    }
  }

  if(!r->contains(idx))
  {
    missed++;
    return;
  }

  const float* row = r->row(idx);
  switch(r->columns)
  {
    case 1:
      outputs.out.value = row[0];
      break;
    case 2:
      outputs.out.value = ossia::vec2f{row[0], row[1]};
      break;
    case 3:
      outputs.out.value = ossia::vec3f{row[0], row[1], row[2]};
      break;
    case 4:
      outputs.out.value = ossia::vec4f{row[0], row[1], row[2], row[3]};
      break;
    default: {
      // Written in place when the list has the size of a row. The binding
      // still copies the list into the outlet, which allocates.
      auto* list = outputs.out.value.target<std::vector<ossia::value>>();
      if(list && list->size() == r->columns)
        for(std::size_t i = 0; i < r->columns; i++)
          (*list)[i] = row[i];
      else
        outputs.out.value = std::vector<ossia::value>(row, row + r->columns);
      break;
    }
  }
}
}
