#pragma once
#include <score_lib_hdf5_export.h>

#include <cstdint>

namespace DataReader
{
/**
 * @brief Whether the HDF5 library can be entered by several threads at once.
 *
 * HDF5 built without --enable-threadsafe (its default, that of most
 * distribution packages, and that of a static Windows build) has global state
 * that no two threads may touch at once. Checked against the headers built
 * with and the library loaded at run time.
 */
SCORE_LIB_HDF5_EXPORT bool hdf5IsThreadSafe() noexcept;

/**
 * @brief Runs the HDF5 work of the Dataset readers one thread at a time,
 * process-wide, when hdf5IsThreadSafe() is false; does nothing otherwise.
 *
 * Every HighFive object, the files included, must be created and destroyed
 * while a HDF5Serial is held.
 *
 * One lock for the process: it lives in score_lib_hdf5, which the Dataset
 * readers and the HDF5 processes share.
 *
 * Only the readers and the workers of the HDF5 processes take it: they run on
 * the task pool, and probes on the GUI thread. It is never taken on the
 * execution or render thread. Waiters are served in order, so
 * a long read that calls yield() between its blocks keeps the wait of a probe
 * to about one block.
 */
class SCORE_LIB_HDF5_EXPORT HDF5Serial
{
public:
  HDF5Serial() noexcept;
  ~HDF5Serial();
  HDF5Serial(const HDF5Serial&) = delete;
  HDF5Serial& operator=(const HDF5Serial&) = delete;

  //! Lets the threads that wait go first, then takes it back.
  void yield() noexcept;

private:
  bool m_held{};
};

namespace detail
{
struct HDF5SerialStats
{
  uint64_t acquisitions{};
  uint64_t yields{};
  //! Most threads seen holding it at once.
  int maxHolders{};
};
SCORE_LIB_HDF5_EXPORT HDF5SerialStats hdf5SerialStats() noexcept;
}
}
