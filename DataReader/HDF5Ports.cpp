#include "HDF5Ports.hpp"

#include <State/Address.hpp>

#include <ossia/network/common/destination_qualifiers.hpp>

#include <DataReader/HDF5Serial.hpp>
#include <DataReader/HDF5ChunkCache.hpp>
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <QFile>

#include <algorithm>
#include <atomic>

namespace DataReader
{
namespace
{
std::atomic_size_t g_budget{256 * 1024 * 1024};

//! "/group/dataset" as an HDF5 path; empty if it is not one
std::string datasetPath(const std::string& accessor)
{
  if(accessor.empty())
    return {};

  auto str = QString::fromStdString(accessor);
  if(str.startsWith('/'))
    str.prepend(":");
  else
    str.prepend(":/");

  auto res = State::parseAddressAccessor(str);
  if(!res)
    return {};
  return "/" + res->address.path.join("/").toStdString();
}

std::string encodePath(const std::string& path)
{
  return QFile::encodeName(QString::fromStdString(path)).toStdString();
}
}

std::size_t hdf5MemoryBudget() noexcept
{
  return g_budget.load(std::memory_order_relaxed);
}

void setHDF5MemoryBudget(std::size_t bytes) noexcept
{
  g_budget.store(bytes, std::memory_order_relaxed);
}

std::pair<std::size_t, std::size_t> hdf5Window(
    const HDF5Source& src, std::size_t row, std::size_t elementSize,
    double before) noexcept
{
  const std::size_t rows = src.rows();
  const std::size_t rowBytes = std::max<std::size_t>(1, src.columns() * elementSize);
  const std::size_t count = std::clamp<std::size_t>(hdf5MemoryBudget() / rowBytes, 1, rows);
  if(count == rows)
    return {0, rows};

  row = std::min(row, rows - 1);
  const auto back = std::size_t(std::clamp(before, 0., 1.) * count);
  const std::size_t first = std::min(row - std::min(row, back), rows - count);
  return {first, count};
}

HDF5SourcePtr openHDF5Source(
    const std::string& filename, const std::string& accessor, uint64_t generation) noexcept
{
  if(filename.empty())
    return {};
  try
  {
    auto path = datasetPath(accessor);
    if(path.empty())
      return {};

    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodePath(filename), HighFive::File::ReadOnly};
    const auto ds = f.getDataSet(path);
    auto dims = ds.getDimensions();
    if(dims.empty() || dims[0] == 0)
      return {};

    auto src = std::make_shared<HDF5Source>();
    src->filename = filename;
    src->dataset = std::move(path);
    src->dims = std::move(dims);
    src->generation = generation;
    return src;
  }
  catch(...)
  {
    return {};
  }
}

template <typename T>
bool readHDF5Rows(
    const HDF5Source& src, std::size_t first, std::size_t count, T* out) noexcept
{
  if(count == 0 || first + count > src.rows())
    return false;
  try
  {
    const std::size_t columns = src.columns();
    std::vector<std::size_t> offset(src.dims.size(), 0);
    std::vector<std::size_t> size = src.dims;

    // In blocks of a few MB, between which a non thread-safe HDF5 is given to
    // the threads that wait for it (a Dataset probe on the GUI thread)
    const std::size_t block
        = std::max<std::size_t>(1, (4 << 20) / std::max<std::size_t>(1, columns * sizeof(T)));

    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodePath(src.filename), HighFive::File::ReadOnly};
    const auto ds = openDataSetCached(f, src.dataset);
    for(std::size_t done = 0; done < count; done += block)
    {
      offset[0] = first + done;
      size[0] = std::min(block, count - done);
      ds.select(offset, size).read_raw(out + done * columns);
      serial.yield();
    }
    return true;
  }
  catch(...)
  {
    return false;
  }
}

template <typename T>
std::shared_ptr<HDF5Rows<T>>
readHDF5Rows(const HDF5SourcePtr& src, std::size_t first, std::size_t count) noexcept
{
  if(!src || count == 0 || first + count > src->rows())
    return {};
  try
  {
    auto res = std::make_shared<HDF5Rows<T>>();
    res->source = src;
    res->first = first;
    res->count = count;
    res->columns = src->columns();
    res->data.resize(count * res->columns);
    if(!readHDF5Rows(*src, first, count, res->data.data()))
      return {};
    return res;
  }
  catch(...)
  {
    return {};
  }
}

template bool readHDF5Rows<float>(
    const HDF5Source&, std::size_t, std::size_t, float*) noexcept;
template std::shared_ptr<HDF5Rows<float>>
readHDF5Rows<float>(const HDF5SourcePtr&, std::size_t, std::size_t) noexcept;
template std::shared_ptr<HDF5Rows<double>>
readHDF5Rows<double>(const HDF5SourcePtr&, std::size_t, std::size_t) noexcept;
}
