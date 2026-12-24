#pragma once

#include <halp/controls.hpp>
#include <halp/file_port.hpp>
#include <halp/meta.hpp>

#include <score_addon_hdf5_export.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

/**
 * The HDF5 processes never enter HDF5 on the execution or render thread.
 *
 * The ports ask the object's worker to open the dataset; the worker reads what
 * the object needs into memory (all of the dataset when it fits the memory
 * budget, a window of it otherwise, a few frames for a texture) and hands it
 * over in the result that the binding applies on the processing thread, where
 * it is swapped in. Whatever the object lets go of is given back to the worker
 * (HDF5Retire), so that its memory is not freed on the processing thread
 * either. Each job opens and closes the file under HDF5Serial: no HDF5 object
 * outlives a job.
 */
namespace DataReader
{
//! A dataset of an HDF5 file, as the worker found it. Immutable: shared by an
//! object and the jobs of its worker.
struct HDF5Source
{
  std::string filename;
  std::string dataset;
  std::vector<std::size_t> dims;
  //! Of the request that opened it
  uint64_t generation{};

  std::size_t rows() const noexcept { return dims.empty() ? 0 : dims[0]; }
  //! The values of one row
  std::size_t columns() const noexcept
  {
    std::size_t n = 1;
    for(std::size_t i = 1; i < dims.size(); i++)
      n *= dims[i];
    return n;
  }
};
using HDF5SourcePtr = std::shared_ptr<const HDF5Source>;

//! Rows [first, first + count) of a dataset, row-major, in memory.
template <typename T>
struct HDF5Rows
{
  HDF5SourcePtr source;
  std::size_t first{};
  std::size_t count{};
  std::size_t columns{};
  std::vector<T> data;

  bool whole() const noexcept { return first == 0 && count == source->rows(); }
  bool contains(std::size_t row) const noexcept
  {
    return row >= first && row - first < count;
  }
  const T* row(std::size_t r) const noexcept { return data.data() + (r - first) * columns; }
};

//! After a window that could not be read (the file moved, a network share
//! gone for a moment), the frames played before it is asked for again
inline constexpr int64_t hdf5_window_retry_frames = 1 << 14;

//! Bytes of a dataset an object keeps in memory: past it, a window of it.
std::size_t hdf5MemoryBudget() noexcept;
SCORE_ADDON_HDF5_TEST_EXPORT void setHDF5MemoryBudget(std::size_t bytes) noexcept;

//! The rows to keep around `row`, `before` (0 to 1) of them before it: all the
//! rows when they fit the budget.
std::pair<std::size_t, std::size_t> hdf5Window(
    const HDF5Source& src, std::size_t row, std::size_t elementSize,
    double before) noexcept;

// On the worker only
//! Opens the dataset at `accessor` ("/group/dataset") of `filename`; null if
//! there is none, or if it is empty.
HDF5SourcePtr openHDF5Source(
    const std::string& filename, const std::string& accessor, uint64_t generation) noexcept;

//! Reads rows [first, first + count) into `out`: false if HDF5 does not
//! convert them.
template <typename T>
bool readHDF5Rows(
    const HDF5Source& src, std::size_t first, std::size_t count, T* out) noexcept;

//! Reads rows [first, first + count): null if HDF5 does not convert them.
template <typename T>
std::shared_ptr<HDF5Rows<T>>
readHDF5Rows(const HDF5SourcePtr& src, std::size_t first, std::size_t count) noexcept;

//! The file and dataset an object asks its worker to open. Made with the
//! object, with room for usual paths, so that a change of file or path on the
//! processing thread copies them without allocating.
struct HDF5Paths
{
  HDF5Paths()
  {
    filename.reserve(1024);
    accessor.reserve(256);
  }
  std::string filename;
  std::string accessor;
  //! Lent to a request that has not been done yet
  std::atomic_bool busy{};
};

//! Lends the paths to a request until it is done or destroyed
struct HDF5PathsLease
{
  std::shared_ptr<HDF5Paths> paths;

  explicit HDF5PathsLease(std::shared_ptr<HDF5Paths> p) noexcept
      : paths{std::move(p)}
  {
  }
  HDF5PathsLease(HDF5PathsLease&&) noexcept = default;
  HDF5PathsLease& operator=(HDF5PathsLease&& other) noexcept
  {
    if(this != &other)
    {
      done();
      paths = std::move(other.paths);
    }
    return *this;
  }
  ~HDF5PathsLease() { done(); }

  //! The paths can be written again
  void done() noexcept
  {
    if(paths)
    {
      paths->busy.store(false, std::memory_order_release);
      paths.reset();
    }
  }
};

//! The worker messages every HDF5 object understands
struct HDF5Open
{
  HDF5PathsLease paths;
  uint64_t generation{};
};

//! Something the processing thread lets go of, to be freed on the worker
struct HDF5Retire
{
  std::shared_ptr<const void> what;
};

//! What the HDF5 objects share: the dataset they are asked for, and how they
//! hand things over to their worker.
struct HDF5ObjectBase
{
  //! Of the last dataset asked for: results of an older request are dropped
  uint64_t generation{};
  //! The ports changed while both paths were lent: opened at the next tick
  bool reload_pending{};
  std::array<std::shared_ptr<HDF5Paths>, 2> paths{
      std::make_shared<HDF5Paths>(), std::make_shared<HDF5Paths>()};

  //! Opens the dataset of the ports, on the worker.
  void reload(this auto& self)
  {
    self.generation++;
    self.reload_pending = false;
    self.request_open();
  }

  //! At the beginning of a tick: a reload that waited for its paths
  void flush_reload(this auto& self)
  {
    if(self.reload_pending)
      self.request_open();
  }

  void request_open(this auto& self)
  {
    if(!self.worker.request)
      return;
    for(auto& p : self.paths)
    {
      if(p->busy.load(std::memory_order_acquire))
        continue;
      p->filename.assign(self.inputs.h5.file.filename);
      p->accessor.assign(self.inputs.accessor.value);
      p->busy.store(true, std::memory_order_relaxed);
      self.reload_pending = false;
      self.worker.request(HDF5Open{HDF5PathsLease{p}, self.generation});
      return;
    }
    self.reload_pending = true;
  }

  //! Frees on the worker
  void retire(this auto& self, std::shared_ptr<const void> what)
  {
    if(what && self.worker.request)
      self.worker.request(HDF5Retire{std::move(what)});
  }
};

struct HDF5FilePort : halp::file_port<"HDF5 file", halp::mmap_file_view>
{
  halp_meta(extensions, "HDF5 files (*.h5 *.hdf5)");
  void update(auto& self) { self.reload(); }
};

struct HDF5AccessorPort : halp::lineedit<"Path", "/">
{
  void update(auto& self) { self.reload(); }
};
}
