// HDF5 datasets and NetCDF-4 variables larger than the memory budget: indexed
// in one pass, then read back by blocks of rows. What a range reads is what
// the file read whole holds; a large file plays through the Dataset node with
// every row at its sample. Large files are written in the build tree and
// removed after.

#include <DataReader/HDF5Reader.hpp>
#include <DataReader/HDF5Serial.hpp>
#include <DataReader/IncludeH5.hpp>
#include <DataReader/NetCDFReader.hpp>
#include <highfive/highfive.hpp>
#include <H5Zdevelop.h>

#include <QFileInfo>
#include <QTemporaryDir>

#include "NetCDFTestFile.hpp"

#include <StreamHarness.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cmath>
#include <vector>

using namespace Dataset;
using namespace Dataset::test;
using namespace DataReader;

namespace
{
QString scratchDir()
{
  return QStringLiteral(HDF5_STREAM_SCRATCH);
}

QString fixture(const char* name)
{
  return QStringLiteral(NETCDF_FIXTURES "/") + QString::fromUtf8(name);
}

// The generated data. Row r: time r ms, x = r % 100000, y = r % 977 - 400.
// (x, y) gives r back: 100000 × 977 is more than the rows.
int64_t xOf(int64_t r)
{
  return r % 100000;
}
int64_t yOf(int64_t r)
{
  return r % 977 - 400;
}
int64_t generatedRow(const ossia::value& a, const ossia::value& b)
{
  if(a.get_type() != ossia::val_type::INT || b.get_type() != ossia::val_type::INT)
    return -1;
  const int64_t x = ossia::convert<int>(a), y = ossia::convert<int>(b);
  for(int64_t k = 0; k < 1000; k++)
    if(const int64_t r = x + 100000 * k; yOf(r) == y)
      return r;
  return -1;
}

//! /data: int64 [rows × 3], (time in ns, x, y).
void writeHDF5(const QString& path, int64_t rows)
{
  HDF5Serial serial;
  HighFive::File f{path.toStdString(), HighFive::File::Truncate};
  auto ds = f.createDataSet<int64_t>(
      "/data", HighFive::DataSpace({std::size_t(rows), std::size_t(3)}));
  constexpr int64_t chunk = 1 << 20;
  std::vector<int64_t> buf;
  buf.reserve(chunk * 3);
  for(int64_t first = 0; first < rows; first += chunk)
  {
    const int64_t n = std::min(chunk, rows - first);
    buf.clear();
    for(int64_t r = first; r < first + n; r++)
    {
      buf.push_back(r * 1'000'000);
      buf.push_back(xOf(r));
      buf.push_back(yOf(r));
    }
    ds.select({std::size_t(first), 0}, {std::size_t(n), std::size_t(3)})
        .write_raw(buf.data());
  }
}

/**
 * A NetCDF-4 file as the netCDF library lays it out: /time, int64
 * "milliseconds since 1970-01-01", a dimension scale; /v, int32 [rows × 2],
 * (x, y), whose first dimension it indexes.
 */
void writeNetCDF(const QString& path, int64_t rows)
{
  HDF5Serial serial;
  HighFive::File f{path.toStdString(), HighFive::File::Truncate};
  auto t = f.createDataSet<int64_t>("/time", HighFive::DataSpace({std::size_t(rows)}));
  t.createAttribute<std::string>("units", std::string("milliseconds since 1970-01-01"));
  auto v = f.createDataSet<int32_t>(
      "/v", HighFive::DataSpace({std::size_t(rows), std::size_t(2)}));

  constexpr int64_t chunk = 1 << 20;
  std::vector<int64_t> tb;
  std::vector<int32_t> vb;
  tb.reserve(chunk);
  vb.reserve(chunk * 2);
  for(int64_t first = 0; first < rows; first += chunk)
  {
    const int64_t n = std::min(chunk, rows - first);
    tb.clear();
    vb.clear();
    for(int64_t r = first; r < first + n; r++)
    {
      tb.push_back(r);
      vb.push_back(int32_t(xOf(r)));
      vb.push_back(int32_t(yOf(r)));
    }
    t.select({std::size_t(first)}, {std::size_t(n)}).write_raw(tb.data());
    v.select({std::size_t(first), 0}, {std::size_t(n), std::size_t(2)})
        .write_raw(vb.data());
  }

  DataReader::test::attachScale(f, v, t, "/time", 2);
}

template <typename R>
StreamPtr sameAsFull(R& reader, const QString& path, Recipe r)
{
  r.format = reader.format();
  Progress p;
  QString error;
  auto full = reader.read(path, r, p, error);
  INFO(error.toStdString());
  REQUIRE(full);
  auto s = reader.openStream(path, r, p, error);
  INFO(error.toStdString());
  REQUIRE(s);
  requireSameColumns(s->schema, *full);
  requireSameRows(*s, *full);
  requireOverview(*s, *full);
  return s;
}
}

namespace
{
//! Decompressions of the chunks of the datasets written with countingFilter:
//! a filter that passes the bytes through, and counts.
std::atomic_int decodes{0};
constexpr H5Z_filter_t countingFilter = 300;
const H5Z_class2_t countingClass{
    H5Z_CLASS_T_VERS, countingFilter, 1, 1, "count", nullptr, nullptr,
    [](unsigned flags, size_t, const unsigned[], size_t n, size_t*, void**) -> size_t {
  if(flags & H5Z_FLAG_REVERSE)
    decodes++;
  return n;
}};

//! /x: doubles, @p rows x @p cols (one dimension when 1), in chunks of
//! @p chunkRows x @p chunkCols, through countingFilter. Cell (r, c):
//! (7 r + c) % 1000.
void writeChunked(
    const QString& path, hsize_t rows, hsize_t cols, hsize_t chunkRows, hsize_t chunkCols)
{
  HDF5Serial serial;
  HighFive::File f{path.toStdString(), HighFive::File::Truncate};
  const int rank = cols > 1 ? 2 : 1;
  const hsize_t dims[2]{rows, cols};
  const hsize_t chunk[2]{chunkRows, chunkCols};
  const hid_t space = H5Screate_simple(rank, dims, nullptr);
  const hid_t dcpl = H5Pcreate(H5P_DATASET_CREATE);
  H5Pset_chunk(dcpl, rank, chunk);
  H5Pset_filter(dcpl, countingFilter, 0, 0, nullptr);
  const hid_t ds = H5Dcreate2(
      f.getId(), "/x", H5T_NATIVE_DOUBLE, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
  std::vector<double> v(std::size_t(rows * cols));
  for(hsize_t r = 0; r < rows; r++)
    for(hsize_t c = 0; c < cols; c++)
      v[r * cols + c] = double((7 * r + c) % 1000);
  H5Dwrite(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data());
  H5Dclose(ds);
  H5Pclose(dcpl);
  H5Sclose(space);
}
}

// Chunks larger than HDF5's own chunk cache (8 MiB a dataset): each one is
// decompressed once while the file is indexed, once while its rows are read
// again in order, and once when the file is read whole, not once per block
// of rows. The rows are those written.
TEST_CASE(
    "HDF5 stream: a chunk larger than HDF5's cache is decompressed once",
    "[addons][hdf5][stream][chunks]")
{
  {
    HDF5Serial serial;
    REQUIRE(H5Zregister(&countingClass) >= 0);
  }
  QTemporaryDir dir{scratchDir() + QStringLiteral("/hdf5-stream-XXXXXX")};
  REQUIRE(dir.isValid());
  struct Case
  {
    const char* what;
    hsize_t rows, cols, chunkRows, chunkCols;
  };
  // 2 chunks of 32 MiB; 4 x 4 chunks of 4 MiB, 16 MiB a band of rows
  for(const Case k : {Case{"one dimension, 32 MiB chunks", hsize_t(1) << 23, 1, hsize_t(1) << 22, 1},
                      Case{"8 columns in chunks of 2", hsize_t(1) << 20, 8, hsize_t(1) << 18, 2}})
  {
    INFO(k.what);
    const QString path = dir.filePath(QString::fromUtf8(k.what).replace(' ', '_') + ".h5");
    writeChunked(path, k.rows, k.cols, k.chunkRows, k.chunkCols);
    const int chunks = int((k.rows / k.chunkRows) * (k.cols / k.chunkCols));

    HDF5Reader reader;
    Recipe r;
    r.format = reader.format();
    r.sheetOrDataset = QStringLiteral("/x");
    Progress p;
    QString error;
    decodes = 0;
    const auto s = reader.openStream(path, r, p, error);
    REQUIRE(s);
    CHECK(decodes == chunks);

    decodes = 0;
    Table rows;
    int64_t wrong = 0;
    const int64_t n = int64_t(k.rows);
    for(int64_t first = 0; first < n; first += 1 << 16)
    {
      const int64_t count = std::min<int64_t>(1 << 16, n - first);
      REQUIRE(s->source->read(first, count, rows, error));
      for(int64_t i = 0; i < count; i++)
        for(hsize_t c = 0; c < k.cols; c++)
          wrong += rows.numeric(c, i)[0] != float((7 * (first + i) + int64_t(c)) % 1000);
    }
    CHECK(wrong == 0);
    CHECK(decodes == chunks);

    decodes = 0;
    const auto full = reader.read(path, r, p, error);
    REQUIRE(full);
    REQUIRE(full->rows == n);
    for(int64_t i = 0; i < n; i += 997)
      for(hsize_t c = 0; c < k.cols; c++)
        wrong += full->numeric(c, i)[0] != float((7 * i + int64_t(c)) % 1000);
    CHECK(wrong == 0);
    CHECK(decodes == chunks);
  }
  HDF5Serial serial;
  H5Zunregister(countingFilter);
}

TEST_CASE("HDF5 stream: a dataset streamed reads as it loads", "[addons][hdf5][stream]")
{
  QTemporaryDir dir{scratchDir() + QStringLiteral("/hdf5-stream-XXXXXX")};
  REQUIRE(dir.isValid());
  const QString path = dir.filePath(QStringLiteral("small.h5"));
  {
    HDF5Serial serial;
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    // Integers, one past int32 in the 5th block: a float column, as read whole
    std::vector<std::vector<int64_t>> imu;
    for(int64_t r = 0; r < 50000; r++)
      imu.push_back({r * 1'000'000, r == 30000 ? int64_t(3'000'000'000) : r % 1000, -(r % 97)});
    f.createDataSet("/imu", imu);
    // Doubles with holes, no time
    std::vector<double> signal;
    for(int r = 0; r < 30000; r++)
      signal.push_back(r % 11 == 3 ? std::nan("") : std::sin(r * 0.01));
    f.createDataSet("/signal", signal);
    // Times in seconds, some of them missing: those rows are not read
    std::vector<std::vector<double>> sensor;
    for(int r = 0; r < 20000; r++)
      sensor.push_back({r % 5000 == 17 ? std::nan("") : r * 0.001, std::cos(r * 0.1)});
    f.createDataSet("/sensor", sensor);
    f.createDataSet("/unsorted", std::vector<std::vector<int64_t>>{{2, 1}, {1, 2}});
  }

  HDF5Reader reader;
  // Blocks that the ranges of rows straddle
  reader.blockRows = 7000;

  Recipe imu;
  imu.sheetOrDataset = QStringLiteral("/imu");
  imu.timeColumn = 0;
  imu.timeUnit = TimeUnit::Nanoseconds;
  auto s = sameAsFull(reader, path, imu);
  CHECK(s->schema.columns[0].type == ossia::val_type::FLOAT);
  CHECK(s->schema.columns[1].type == ossia::val_type::INT);
  imu.format = reader.format();
  // Integers: a float and, past float32, an int64 each
  CHECK(reader.memoryEstimate(path, imu) == 50000 * (2 * 12 + 8));

  Recipe signal;
  signal.sheetOrDataset = QStringLiteral("/signal");
  signal.rate = 100.;
  s = sameAsFull(reader, path, signal);
  CHECK(s->schema.time.empty());

  Recipe sensor;
  sensor.sheetOrDataset = QStringLiteral("/sensor");
  sensor.timeColumn = 0;
  s = sameAsFull(reader, path, sensor);
  CHECK(s->schema.rows == 20000 - 4);

  // The first rows only, at a block boundary or not
  for(int64_t maxRows : {14000, 9999})
  {
    INFO(maxRows);
    imu.maxRows = maxRows;
    s = sameAsFull(reader, path, imu);
    CHECK(s->schema.rows == maxRows);
  }

  // With the default blocks
  reader.blockRows = 0;
  imu.maxRows = -1;
  sameAsFull(reader, path, imu);

  // Rows out of order within a block are sorted, as when read whole; a
  // block before the end of the one before it cannot be streamed
  Recipe unsorted;
  unsorted.sheetOrDataset = QStringLiteral("/unsorted");
  unsorted.timeColumn = 0;
  sameAsFull(reader, path, unsorted);
  reader.blockRows = 1;
  unsorted.format = reader.format();
  Progress p;
  QString error;
  CHECK(!reader.openStream(path, unsorted, p, error));
  CHECK(error.contains(QStringLiteral("time order")));

  // As stored: streamed without a sort, in the order of the file, the time
  // that goes back playing at the one before it; the same read whole
  unsorted.order = RowOrder::AsStored;
  for(const int64_t blocks : {1, 2})
  {
    INFO("block rows " << blocks);
    reader.blockRows = blocks;
    auto stored = sameAsFull(reader, path, unsorted);
    CHECK(stored->schema.time == std::vector<int64_t>{2'000'000'000, 2'000'000'000});
    Table rows;
    REQUIRE(stored->source->read(0, 2, rows, error));
    CHECK(rows.numeric(0, 0)[0] == 1.f);
    CHECK(rows.numeric(0, 1)[0] == 2.f);
  }
}

// Ids, and in another block the largest integer, as a sentinel: the exact
// values are the same read whole and played from the file.
TEST_CASE("HDF5 stream: exact integers beside the largest one", "[addons][hdf5][stream][exact]")
{
  QTemporaryDir dir{scratchDir() + QStringLiteral("/hdf5-stream-XXXXXX")};
  REQUIRE(dir.isValid());
  const QString path = dir.filePath(QStringLiteral("sentinel.h5"));
  std::vector<int64_t> ids;
  for(int64_t r = 0; r < 300; r++)
    ids.push_back(r == 150 ? INT64_MAX : 16'777'217 + 2 * r);
  {
    HDF5Serial serial;
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/ids", ids);
  }
  HDF5Reader reader;
  reader.blockRows = 100;
  Recipe r;
  r.sheetOrDataset = QStringLiteral("/ids");
  const auto s = sameAsFull(reader, path, r);

  r.format = reader.format();
  Progress p;
  QString error;
  const auto full = reader.read(path, r, p, error);
  REQUIRE(full);
  Table rows;
  REQUIRE(s->source->read(0, 300, rows, error));
  REQUIRE(full->columns[0].exact >= 0);
  REQUIRE(rows.columns[0].exact >= 0);
  int wrong = 0;
  for(int64_t i = 0; i < 300; i++)
    if(*full->exact(0, i) != ids[i] || *rows.exact(0, i) != ids[i])
      wrong++;
  CHECK(wrong == 0);
}

TEST_CASE("NetCDF stream: a variable streamed reads as it loads", "[addons][netcdf][stream]")
{
  NetCDFReader reader;
  reader.blockRows = 2;

  // Coordinate in CF hours as the time; packed, filled and out of range
  // values; two dimensions with missing_value and valid_min
  for(const char* var : {"/temp", "/wind", "/count"})
  {
    INFO(var);
    Recipe r;
    r.sheetOrDataset = QString::fromUtf8(var);
    r.timeColumn = 0;
    auto s = sameAsFull(reader, fixture("weather.nc"), r);
    CHECK(s->schema.rows == 6);
  }

  // No time column: the coordinate is a column of ISO 8601 dates
  Recipe wind;
  wind.sheetOrDataset = QStringLiteral("/wind");
  wind.timeColumn = -1;
  wind.rate = 1.;
  auto s = sameAsFull(reader, fixture("weather.nc"), wind);
  REQUIRE(s->schema.columns.size() == 4);
  CHECK(s->schema.columns[0].storage == Storage::Generic);
  wind.format = reader.format();
  CHECK(reader.memoryEstimate(fixture("weather.nc"), wind)
        == 6 * int64_t(sizeof(ossia::value) + 32 + 3 * 4));

  // Exact integer epochs, in a block of 3 rows and another
  Recipe epoch;
  epoch.sheetOrDataset = QStringLiteral("/v");
  epoch.timeColumn = 0;
  reader.blockRows = 3;
  sameAsFull(reader, fixture("epoch.nc"), epoch);

  // NetCDF-3 is refused, as when read whole
  Progress p;
  QString error;
  Recipe classic;
  classic.format = reader.format();
  CHECK(!reader.openStream(fixture("classic.nc"), classic, p, error));
  CHECK(error.contains(QStringLiteral("NetCDF-3")));
}

TEST_CASE(
    "HDF5 / NetCDF stream: large files play from their file",
    "[addons][hdf5][netcdf][stream][large]")
{
  QTemporaryDir dir{scratchDir() + QStringLiteral("/hdf5-stream-XXXXXX")};
  REQUIRE(dir.isValid());

  SECTION("HDF5: 7 M rows of 3 int64, 168 MB")
  {
    constexpr int64_t rows = 7'000'000;
    const QString path = dir.filePath(QStringLiteral("big.h5"));
    writeHDF5(path, rows);
    HDF5Reader reader;
    Recipe r;
    r.format = reader.format();
    r.timeColumn = 0;
    r.timeUnit = TimeUnit::Nanoseconds;
    CHECK(reader.memoryEstimate(path, r) == rows * (2 * 12 + 8));
    Progress p;
    QString error;
    const auto t0 = std::chrono::steady_clock::now();
    auto s = reader.openStream(path, r, p, error);
    const double indexing = seconds(std::chrono::steady_clock::now() - t0);
    INFO(error.toStdString());
    REQUIRE(s);
    std::printf(
        "HDF5: %.0f MB indexed in %.2f s\n", double(QFileInfo{path}.size()) / 1e6,
        indexing);
    REQUIRE(s->schema.rows == rows);
    CHECK(s->schema.time.back() == (rows - 1) * 1'000'000);
    playThrough(StreamWindow::create(s, 1024), "HDF5", rows, &generatedRow);
    s.reset();
    QFile::remove(path);
  }

  SECTION("NetCDF: 10 M rows of a CF time and 2 int32, 160 MB")
  {
    constexpr int64_t rows = 10'000'000;
    const QString path = dir.filePath(QStringLiteral("big.nc"));
    writeNetCDF(path, rows);
    NetCDFReader reader;
    Recipe r;
    r.format = reader.format();
    r.sheetOrDataset = QStringLiteral("/v");
    r.timeColumn = 0;
    CHECK(reader.memoryEstimate(path, r) == rows * (2 * 12 + 8));
    Progress p;
    QString error;
    const auto t0 = std::chrono::steady_clock::now();
    auto s = reader.openStream(path, r, p, error);
    const double indexing = seconds(std::chrono::steady_clock::now() - t0);
    INFO(error.toStdString());
    REQUIRE(s);
    std::printf(
        "NetCDF: %.0f MB indexed in %.2f s\n", double(QFileInfo{path}.size()) / 1e6,
        indexing);
    REQUIRE(s->schema.rows == rows);
    REQUIRE(s->schema.columns.size() == 2);
    CHECK(s->schema.time.back() == (rows - 1) * 1'000'000);
    playThrough(StreamWindow::create(s, 1024), "NetCDF", rows, &generatedRow);
    s.reset();
    QFile::remove(path);
  }
}

// The orders that need no sort play from the file as they read whole
TEST_CASE("HDF5 / NetCDF stream: every order of rows read as when loaded", "[addons][hdf5][netcdf][stream]")
{
  QTemporaryDir dir{scratchDir() + QStringLiteral("/hdf5-stream-XXXXXX")};
  REQUIRE(dir.isValid());
  const QString path = dir.filePath(QStringLiteral("late.h5"));
  std::vector<std::vector<int64_t>> rows;
  // Every 7th row is late
  for(int64_t r = 0; r < 1000; r++)
    rows.push_back({r % 7 == 6 ? r - 5 : r, r});
  {
    HDF5Serial serial;
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/v", rows);
  }
  HDF5Reader hdf5;
  NetCDFReader netcdf;
  hdf5.blockRows = netcdf.blockRows = 100;
  const auto check = [&](auto& reader, RowOrder order) {
    Recipe r;
    r.format = reader.format();
    r.sheetOrDataset = QStringLiteral("/v");
    r.timeColumn = 0;
    r.timeUnit = TimeUnit::Milliseconds;
    r.order = order;
    Progress p;
    QString error;
    const auto t = reader.read(path, r, p, error);
    INFO(error.toStdString());
    REQUIRE(t);
    if(streamable(order))
      sameAsFull(reader, path, r);
    return t;
  };
  for(const auto order : {RowOrder::AsStored, RowOrder::SkipLate,
                          RowOrder::AsStoredReversed, RowOrder::SkipLateReversed})
  {
    INFO("order " << int(order));
    const auto a = check(hdf5, order);
    const auto b = check(netcdf, order);
    // Reversed, the late rows are those before them in the file
    if(order == RowOrder::SkipLate)
      CHECK(a->rows == 1000 - 142);
    if(forwardOrder(order) == RowOrder::AsStored)
      CHECK(a->rows == 1000);
    CHECK(a->rows == b->rows);
    CHECK(a->time == b->time);
    REQUIRE(a->columns.size() == b->columns.size());
    CHECK(a->numeric(0, 0)[0] == (isReversed(order) ? 999.f : 0.f));
    CHECK(b->numeric(0, 0)[0] == a->numeric(0, 0)[0]);
  }
}
