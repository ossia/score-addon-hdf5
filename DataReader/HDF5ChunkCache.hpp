#pragma once
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace DataReader
{
/**
 * @brief The most memory the chunk cache of one open dataset takes: 64 MiB.
 *
 * Alongside the Dataset memory budget, as the overview of a streamed file
 * (Dataset::Overview, 64 MiB): one per dataset being read or played.
 */
inline constexpr std::size_t maxChunkCacheBytes = std::size_t(64) << 20;

/**
 * @brief The bytes of decompressed chunks that hold one band of rows of @p ds:
 * a chunk times the chunks across its other dimensions. 0 if it is not
 * chunked.
 *
 * The readers read a dataset by ranges of rows; a chunk not held is
 * decompressed again for each range that touches it.
 */
inline std::size_t chunkBandBytes(const HighFive::DataSet& ds)
{
  const auto dcpl = ds.getCreatePropertyList();
  if(H5Pget_layout(dcpl.getId()) != H5D_CHUNKED)
    return 0;
  const auto dims = ds.getDimensions();
  const int rank = H5Pget_chunk(dcpl.getId(), 0, nullptr);
  if(rank <= 0 || std::size_t(rank) != dims.size())
    return 0;
  std::vector<hsize_t> chunk(static_cast<std::size_t>(rank));
  H5Pget_chunk(dcpl.getId(), rank, chunk.data());
  std::size_t bytes = ds.getDataType().getSize();
  for(int d = 0; d < rank; d++)
  {
    if(chunk[d] == 0)
      return 0;
    // Along the rows, one chunk; along the others, as many as they span
    const std::size_t n = d == 0 ? 1 : std::size_t((dims[d] + chunk[d] - 1) / chunk[d]);
    const std::size_t k = std::size_t(chunk[d]) * n;
    if(bytes > SIZE_MAX / k)
      return SIZE_MAX;
    bytes *= k;
  }
  return bytes;
}

/**
 * @brief Dataset @p path of @p parent, with a chunk cache that holds a band
 * of its rows when HDF5's default one (8 MiB per dataset) does not, up to
 * maxChunkCacheBytes.
 *
 * Each chunk is then decompressed once while its rows are read in order,
 * not once per range of rows. Past the bound, HDF5's default.
 */
template <typename Parent>
HighFive::DataSet openDataSetCached(const Parent& parent, const std::string& path)
{
  std::size_t bytes{}, slots{};
  {
    auto ds = parent.getDataSet(path);
    bytes = chunkBandBytes(ds);
    std::size_t current{};
    double w0{};
    const auto dapl = ds.getAccessPropertyList();
    if(H5Pget_chunk_cache(dapl.getId(), &slots, &current, &w0) < 0 || bytes == 0
       || bytes <= current || bytes > maxChunkCacheBytes)
      return ds;
  }
  // Opened again once closed: a dataset open already keeps the cache it was
  // opened with. Chunks read whole go first: the rows are read in order.
  HighFive::DataSetAccessProps dapl;
  dapl.add(HighFive::Caching{std::max<std::size_t>(slots, 521), bytes, 1.});
  return parent.getDataSet(path, dapl);
}
}
