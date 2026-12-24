#include "HDF5Serial.hpp"

#include <H5public.h>

#include <atomic>

namespace DataReader
{
namespace
{
// FIFO ticket lock: a thread that waits for it is served before one that comes
// later, which a std::mutex does not promise, so yield() really lets a waiting
// probe through. Waits block in the kernel (atomic wait), they do not spin.
struct Serial
{
  alignas(64) std::atomic<uint32_t> next{};
  alignas(64) std::atomic<uint32_t> serving{};

  std::atomic<uint64_t> acquisitions{};
  std::atomic<uint64_t> yields{};
  std::atomic_int holders{};
  std::atomic_int maxHolders{};

  void lock() noexcept
  {
    const uint32_t ticket = next.fetch_add(1, std::memory_order_relaxed);
    for(uint32_t s = serving.load(std::memory_order_acquire); s != ticket;
        s = serving.load(std::memory_order_acquire))
      serving.wait(s, std::memory_order_acquire);

    acquisitions.fetch_add(1, std::memory_order_relaxed);
    const int h = holders.fetch_add(1, std::memory_order_relaxed) + 1;
    int m = maxHolders.load(std::memory_order_relaxed);
    while(h > m && !maxHolders.compare_exchange_weak(m, h, std::memory_order_relaxed))
      ;
  }

  void unlock() noexcept
  {
    holders.fetch_sub(1, std::memory_order_relaxed);
    serving.fetch_add(1, std::memory_order_release);
    serving.notify_all();
  }

  bool waitedFor() const noexcept
  {
    return next.load(std::memory_order_relaxed) - serving.load(std::memory_order_relaxed)
           > 1;
  }
};

Serial& serial() noexcept
{
  static Serial s;
  return s;
}
}

bool hdf5IsThreadSafe() noexcept
{
#if defined(SCORE_HDF5_FORCE_SERIAL) || !defined(H5_HAVE_THREADSAFE)
  return false;
#else
  // The headers may come from a thread-safe build and the library loaded from
  // another one
  static const bool safe = [] {
    hbool_t ts = false;
    return H5is_library_threadsafe(&ts) >= 0 && ts;
  }();
  return safe;
#endif
}

HDF5Serial::HDF5Serial() noexcept
    : m_held{!hdf5IsThreadSafe()}
{
  if(m_held)
    serial().lock();
}

HDF5Serial::~HDF5Serial()
{
  if(m_held)
    serial().unlock();
}

void HDF5Serial::yield() noexcept
{
  if(!m_held)
    return;
  auto& s = serial();
  if(!s.waitedFor())
    return;
  s.yields.fetch_add(1, std::memory_order_relaxed);
  s.unlock();
  s.lock();
}

namespace detail
{
HDF5SerialStats hdf5SerialStats() noexcept
{
  auto& s = serial();
  return {
      s.acquisitions.load(std::memory_order_relaxed),
      s.yields.load(std::memory_order_relaxed),
      s.maxHolders.load(std::memory_order_relaxed)};
}
}
}
