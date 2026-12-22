// The Dataset reader: a dataset of the file read whole into a table, on a
// worker thread, where a file it cannot read is an error and not a crash.
// The HDF5 processes are tested through score's binding in HDF5ExecTest.cpp.

#include <DataReader/HDF5Reader.hpp>
#include <Dataset/Readers/MappedFile.hpp>

#include <ossia/math/safe_math.hpp>

#include <highfive/highfive.hpp>

#include <H5Zdevelop.h>

#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace
{
//! A file of datasets in groups: numbers in one, two, three dimensions, text
struct DatasetFixture
{
  QTemporaryDir dir;
  QString path = dir.filePath("tables.h5");

  DatasetFixture()
  {
    REQUIRE(dir.isValid());
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/signal", std::vector<double>{0.5, 1.5, std::nan(""), 3.5});
    auto g = f.createGroup("/imu/raw");
    // Rows of (time in ns since the epoch, x, y): 3 columns
    std::vector<std::vector<int64_t>> imu;
    for(int64_t r = 0; r < 5; r++)
      imu.push_back({1'700'000'000'000'000'000 + r * 1'000'001, 10 * r, -r});
    g.createDataSet("accel", imu);
    f.createDataSet("/cube", std::vector<std::vector<std::vector<float>>>(
                                 2, std::vector<std::vector<float>>(2, std::vector<float>(2, 1.f))));
    f.createDataSet<std::string>("/names", HighFive::DataSpace({3}));
  }
};

Dataset::TablePtr read(const QString& path, Dataset::Recipe r, QString& error)
{
  DataReader::HDF5Reader reader;
  r.format = reader.format();
  Dataset::Progress progress;
  return reader.read(path, r, progress, error);
}

std::vector<float> column(const Dataset::Table& t, std::size_t c)
{
  REQUIRE(t.columns[c].storage == Dataset::Storage::Numeric);
  std::vector<float> res;
  for(int64_t r = 0; r < t.rows; r++)
  {
    const float f = t.numeric(c, r)[0];
    res.push_back(ossia::safe_isnan(f) ? -999.f : f);
  }
  return res;
}
}

TEST_CASE("the HDF5 dataset reader lists the datasets that are tables", "[addons][hdf5]")
{
  const DatasetFixture fx;
  QString error;
  CHECK(
      DataReader::listHDF5Datasets(fx.path, error)
      == std::vector<QString>{"/imu/raw/accel", "/signal"});

  DataReader::HDF5Reader reader;
  auto p = reader.probe(fx.path, error);
  INFO(error.toStdString());
  REQUIRE(p);
  CHECK(p->parts == std::vector<QString>{"/imu/raw/accel", "/signal"});
  CHECK(p->suggested.format == "hdf5");
  CHECK(p->suggested.sheetOrDataset == "/imu/raw/accel");
  CHECK(p->names == std::vector<std::string>{"col0", "col1", "col2"});
  // Nanoseconds since the epoch do not fit an int
  CHECK(
      p->types
      == std::vector<ossia::val_type>{
          ossia::val_type::FLOAT, ossia::val_type::INT, ossia::val_type::INT});
  REQUIRE(p->preview.size() == 5);
  CHECK(p->preview[2][1] == "20");

  Dataset::Recipe hint = p->suggested;
  hint.sheetOrDataset = QStringLiteral("/signal");
  p = reader.reprobe(fx.path, hint, error);
  REQUIRE(p);
  CHECK(p->suggested.sheetOrDataset == "/signal");
  CHECK(p->names == std::vector<std::string>{"signal"});
}

// GWOSC strain files hold a mask of 32 rows and metadata before the strain
// itself, by path: the data is the dataset of the most values.
TEST_CASE("an HDF5 probe suggests its largest dataset and says what each holds", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("strain.hdf5");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/meta/GPSstart", int64_t(1126259447));
    f.createDataSet("/quality/injections/Injmask", std::vector<uint32_t>(32, 1u));
    f.createDataSet("/quality/simple/DQmask", std::vector<int16_t>(32, 1));
    f.createDataSet("/strain/Strain", std::vector<double>(900, 0.5));
    // As many values as the strain, in two dimensions: after it by path
    f.createDataSet("/xyz", std::vector<std::vector<float>>(300, std::vector<float>(3, 1.f)));
    f.createDataSet("/eeg", std::vector<std::vector<float>>(100, std::vector<float>(4, 1.f)));
    f.createDataSet<std::string>("/quality/names", HighFive::DataSpace({3}));
  }

  DataReader::HDF5Reader reader;
  QString error;
  auto p = reader.probe(path, error);
  INFO(error.toStdString());
  REQUIRE(p);
  CHECK(
      p->parts
      == std::vector<QString>{
          "/eeg", "/quality/injections/Injmask", "/quality/simple/DQmask", "/strain/Strain",
          "/xyz"});
  CHECK(
      p->partDetails
      == std::vector<QString>{
          "100 rows × 4 columns, float32", "32 rows, uint32", "32 rows, int16",
          "900 rows, float64", "300 rows × 3 columns, float32"});
  CHECK(p->suggested.sheetOrDataset == "/strain/Strain");
  CHECK(p->names == std::vector<std::string>{"Strain"});

  // Another one asked stays: the suggestion is only for a file probed anew
  Dataset::Recipe hint = p->suggested;
  hint.sheetOrDataset = QStringLiteral("/quality/injections/Injmask");
  p = reader.reprobe(path, hint, error);
  REQUIRE(p);
  CHECK(p->suggested.sheetOrDataset == "/quality/injections/Injmask");
  CHECK(p->names == std::vector<std::string>{"Injmask"});
  // One that is not in the file: the largest
  hint.sheetOrDataset = QStringLiteral("/gone");
  p = reader.reprobe(path, hint, error);
  REQUIRE(p);
  CHECK(p->suggested.sheetOrDataset == "/strain/Strain");

  // A recipe without a dataset reads the first one, as saved recipes did
  Dataset::Recipe none;
  const auto t = read(path, none, error);
  REQUIRE(t);
  CHECK(t->rows == 100);
}

TEST_CASE("an HDF5 dataset of one dimension reads as one column", "[addons][hdf5]")
{
  const DatasetFixture fx;
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = QStringLiteral("/signal");
  r.rate = 10.;
  const auto t = read(fx.path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->valid());
  REQUIRE(t->columns.size() == 1);
  CHECK(t->columns[0].name == "signal");
  CHECK(t->columns[0].type == ossia::val_type::FLOAT);
  CHECK(t->time.empty());
  CHECK(t->rate == 10.);
  CHECK(column(*t, 0) == std::vector<float>{0.5f, 1.5f, -999.f, 3.5f});
  CHECK(t->columns[0].nonFinite == 1);
}

TEST_CASE("an HDF5 dataset of two dimensions reads every column", "[addons][hdf5]")
{
  const DatasetFixture fx;
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = QStringLiteral("/imu/raw/accel");

  SECTION("all of them")
  {
    const auto t = read(fx.path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    REQUIRE(t->columns.size() == 3);
    CHECK(t->rows == 5);
    CHECK(column(*t, 1) == std::vector<float>{0.f, 10.f, 20.f, 30.f, 40.f});
    CHECK(column(*t, 2) == std::vector<float>{0.f, -1.f, -2.f, -3.f, -4.f});
    CHECK(t->columns[1].type == ossia::val_type::INT);
  }

  SECTION("the first as the time, exactly, and a few rows")
  {
    r.timeColumn = 0;
    r.timeUnit = Dataset::TimeUnit::EpochNanoseconds;
    r.maxRows = 3;
    const auto t = read(fx.path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    REQUIRE(t->columns.size() == 2);
    CHECK(t->columns[0].name == "col1");
    CHECK(
        t->time
        == std::vector<int64_t>{
            1'700'000'000'000'000'000, 1'700'000'000'001'000'001,
            1'700'000'000'002'000'002});
    CHECK(column(*t, 1) == std::vector<float>{0.f, -1.f, -2.f});

    DataReader::HDF5Reader reader;
    r.maxRows = -1;
    CHECK(reader.timeSpan(fx.path, r) == 4 * 1'000'001);
  }

  SECTION("integers as sample indices, at the recipe's rate")
  {
    r.timeColumn = 1;
    r.timeUnit = Dataset::TimeUnit::SampleIndex;
    r.rate = 100.;
    const auto t = read(fx.path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    CHECK(
        t->time
        == std::vector<int64_t>{
            0, 100'000'000, 200'000'000, 300'000'000, 400'000'000});
    DataReader::HDF5Reader reader;
    CHECK(reader.timeSpan(fx.path, r) == 400'000'000);
  }

  SECTION("some of them")
  {
    r.columns = {2};
    const auto t = read(fx.path, r, error);
    REQUIRE(t);
    REQUIRE(t->columns.size() == 1);
    CHECK(t->columns[0].name == "col2");
  }

  SECTION("no time column past the last one")
  {
    r.timeColumn = 3;
    CHECK_FALSE(read(fx.path, r, error));
    CHECK(!error.isEmpty());
  }
}

TEST_CASE("an HDF5 file the dataset reader cannot read is an error", "[addons][hdf5]")
{
  const DatasetFixture fx;
  QString error;
  Dataset::Recipe r;
  DataReader::HDF5Reader reader;

  SECTION("three dimensions")
  {
    r.sheetOrDataset = QStringLiteral("/cube");
    CHECK_FALSE(read(fx.path, r, error));
    CHECK(error.contains("3 dimensions"));
  }

  SECTION("text")
  {
    r.sheetOrDataset = QStringLiteral("/names");
    CHECK_FALSE(read(fx.path, r, error));
    CHECK(error.contains("numbers"));
  }

  SECTION("no such dataset")
  {
    r.sheetOrDataset = QStringLiteral("/imu/nothing");
    CHECK_FALSE(read(fx.path, r, error));
    CHECK(error.contains("/imu/nothing"));
  }

  SECTION("not an HDF5 file")
  {
    const QString bad = fx.dir.filePath("bad.h5");
    QFile f{bad};
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write("\x89HDF\r\n\x1a\n this is not an HDF5 file");
    f.close();
    CHECK_FALSE(read(bad, r, error));
    CHECK(!error.isEmpty());
    error.clear();
    CHECK_FALSE(reader.probe(bad, error));
    CHECK(!error.isEmpty());
    CHECK(DataReader::listHDF5Datasets(bad, error).empty());
    r.timeColumn = 0;
    CHECK_FALSE(reader.timeSpan(bad, r));
  }

  SECTION("a file cut short")
  {
    QFile src{fx.path};
    REQUIRE(src.open(QIODevice::ReadOnly));
    const QByteArray all = src.readAll();
    const QString cut = fx.dir.filePath("cut.h5");
    QFile f{cut};
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(all.left(all.size() / 2));
    f.close();
    // Whatever HDF5 still finds in it, nothing throws out of the reader
    REQUIRE_NOTHROW(reader.probe(cut, error));
    for(auto ds : {"/signal", "/imu/raw/accel"})
    {
      r.sheetOrDataset = QString::fromLatin1(ds);
      REQUIRE_NOTHROW(read(cut, r, error));
    }
  }

  SECTION("no table in it")
  {
    const QString empty = fx.dir.filePath("empty.h5");
    {
      HighFive::File f{empty.toStdString(), HighFive::File::Truncate};
      f.createGroup("/nothing/here");
    }
    CHECK_FALSE(reader.probe(empty, error));
    CHECK(error.contains("no dataset"));
    CHECK_FALSE(read(empty, r, error));
  }
}

TEST_CASE("an HDF5 read stops when cancelled", "[addons][hdf5]")
{
  const DatasetFixture fx;
  DataReader::HDF5Reader reader;
  Dataset::Progress progress;
  progress.cancel = true;
  QString error;
  Dataset::Recipe r;
  CHECK_FALSE(reader.read(fx.path, r, progress, error));
  CHECK(error == "Cancelled");
}

// 10000 rows a millisecond apart, but row 5000 at 100 s: valid data, not in
// time order, its latest time far from both ends. The span is that of the
// table read.
// Two times that each fit in int64 nanoseconds can be more than 2^63 apart:
// the span is not known rather than wrapped around.
TEST_CASE("the time span of HDF5 times further apart than int64 holds", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("far.h5");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet(
        "/far", std::vector<std::vector<int64_t>>{
                    {-5'000'000'000'000'000'000, 1}, {5'000'000'000'000'000'000, 2}});
  }
  Dataset::Recipe r;
  r.sheetOrDataset = QStringLiteral("/far");
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::Nanoseconds;
  DataReader::HDF5Reader reader;
  CHECK_FALSE(reader.timeSpan(path, r));
}

TEST_CASE("the time span of an HDF5 dataset not in time order", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("unsorted.h5");
  constexpr int64_t n = 10000;
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    std::vector<std::vector<double>> rows(n, std::vector<double>(2));
    for(int64_t i = 0; i < n; i++)
    {
      rows[i][0] = i == n / 2 ? 100. : double(i) * 0.001;
      rows[i][1] = double(i);
    }
    f.createDataSet("/log", rows);
  }
  Dataset::Recipe r;
  r.sheetOrDataset = QStringLiteral("/log");
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::Seconds;
  QString error;
  const auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->time.size() == std::size_t(n));
  const auto [lo, hi] = std::minmax_element(t->time.begin(), t->time.end());
  CHECK(*hi - *lo == 100'000'000'000);
  DataReader::HDF5Reader reader;
  CHECK(reader.timeSpan(path, r) == std::optional<int64_t>{100'000'000'000});
}

// A chunked dataset of 2^61 rows of which none is written: a few KiB on disk,
// past what an int64 counts of its bytes. Its estimate is past the budget, so
// it plays from the file; read whole, it is refused before anything is
// reserved. A dataset of 4 Mi rows, under the budget, reads.
TEST_CASE("an HDF5 dataset that says it holds more than the memory budget", "[addons][hdf5][limits]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("huge.h5");
  constexpr int64_t huge = int64_t(1) << 61;
  constexpr int64_t large = int64_t(4) << 20;
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    HighFive::DataSetCreateProps chunked;
    chunked.add(HighFive::Chunking({1024}));
    f.createDataSet<float>(
        "/huge", HighFive::DataSpace({hsize_t(huge)}, {HighFive::DataSpace::UNLIMITED}),
        chunked);
    f.createDataSet("/large", std::vector<float>(std::size_t(large), 0.5f));
  }
  CHECK(QFileInfo{path}.size() < 64 * 1024 * 1024);

  DataReader::HDF5Reader reader;
  Dataset::Recipe r;
  r.format = reader.format();
  r.sheetOrDataset = "/huge";
  r.timeColumn = -1;
  const int64_t estimate = reader.memoryEstimate(path, r);
  INFO("estimate " << estimate);
  CHECK(estimate > Dataset::detail::decodeLimit());
  QString error;
  CHECK(!read(path, r, error));
  INFO(error.toStdString());
  CHECK(error.contains(QString::number(huge)));
  CHECK(error.contains("budget"));

  r.sheetOrDataset = "/large";
  error.clear();
  CHECK(reader.memoryEstimate(path, r) == large * 4);
  const auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  CHECK(t->rows == large);

  // Past a budget of 1 MiB its 16 MiB are refused; asked for whole, read
  struct Budget
  {
    Budget() { Dataset::detail::setMemoryBudget(int64_t(1) << 20); }
    ~Budget() { Dataset::detail::setMemoryBudget(Dataset::detail::defaultMemoryBudget); }
  } budget;
  error.clear();
  CHECK(!read(path, r, error));
  CHECK(error.contains("budget"));
  Dataset::detail::TableLimit whole{Dataset::detail::maxDecodedBatch};
  error.clear();
  const auto w = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(w);
  CHECK(w->rows == large);
}

// Integers past float32 keep an int64 each too: 12 bytes a value, not 4.
// Estimated as such, a file that holds 4 bytes a value under the budget
// but not 12 plays from the file instead of being read whole and refused.
TEST_CASE(
    "an HDF5 dataset of large integers counts their exact values",
    "[addons][hdf5][limits]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("ids.h5");
  constexpr int64_t rows = int64_t(1) << 20;
  {
    std::vector<int64_t> ids(static_cast<std::size_t>(rows));
    for(int64_t i = 0; i < rows; i++)
      ids[std::size_t(i)] = (int64_t(1) << 40) + i;
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/ids", ids);
  }

  DataReader::HDF5Reader reader;
  Dataset::Recipe r;
  r.format = reader.format();
  r.sheetOrDataset = "/ids";
  r.timeColumn = -1;
  CHECK(reader.memoryEstimate(path, r) == rows * 12);

  // 8 MiB: the 4 MiB of their floats fit, not the 12 MiB with their values
  struct Budget
  {
    Budget() { Dataset::detail::setMemoryBudget(int64_t(8) << 20); }
    ~Budget() { Dataset::detail::setMemoryBudget(Dataset::detail::defaultMemoryBudget); }
  } budget;
  CHECK(reader.memoryEstimate(path, r) > Dataset::detail::tableLimit());
  QString error;
  CHECK(!read(path, r, error));
  CHECK(error.contains("budget"));
}

TEST_CASE("an HDF5 dataset compressed with deflate", "[addons][hdf5]")
{
  CHECK(H5Zfilter_avail(H5Z_FILTER_DEFLATE) > 0);

  // A NetCDF-4 file is an HDF5 file: /wind is shuffled and deflated
  const QString path = QStringLiteral(NETCDF_FIXTURES "/deflate.nc");
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = "/wind";
  const auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->columns.size() == 3);
  CHECK(column(*t, 2) == std::vector<float>{1.f, 2.f, 3.f, 4.f, 5.f, 6.f});
}

// The dataset of the most values may not be one that reads as a table: a
// recording laid out [channels, time], or one of a filter this HDF5 has not.
// The file still opens, on the largest that reads, all of them listed.
TEST_CASE("an HDF5 file whose largest dataset cannot be read suggests another", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("wide.h5");
  // A filter there when the file is written, gone when it is read
  static constexpr H5Z_filter_t filter = 300;
  const H5Z_class2_t none{
      H5Z_CLASS_T_VERS, filter, 1, 1, "gone", nullptr, nullptr,
      [](unsigned, size_t, const unsigned[], size_t n, size_t*, void**) { return n; }};
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet<float>("/audio", HighFive::DataSpace({2, 100000}));
    f.createDataSet("/small", std::vector<double>{1., 2.});
    f.createDataSet("/table", std::vector<std::vector<double>>(5, {1., 2.}));

    REQUIRE(H5Zregister(&none) >= 0);
    const hsize_t dims[1] = {5000};
    const hid_t space = H5Screate_simple(1, dims, nullptr);
    const hid_t props = H5Pcreate(H5P_DATASET_CREATE);
    H5Pset_chunk(props, 1, dims);
    H5Pset_filter(props, filter, H5Z_FLAG_MANDATORY, 0, nullptr);
    const hid_t ds = H5Dcreate2(
        f.getId(), "/filtered", H5T_NATIVE_FLOAT, space, H5P_DEFAULT, props, H5P_DEFAULT);
    REQUIRE(ds >= 0);
    const std::vector<float> values(5000, 1.f);
    REQUIRE(H5Dwrite(ds, H5T_NATIVE_FLOAT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
    H5Dclose(ds);
    H5Pclose(props);
    H5Sclose(space);
  }
  REQUIRE(H5Zunregister(filter) >= 0);

  DataReader::HDF5Reader reader;
  QString error;
  auto p = reader.probe(path, error);
  INFO(error.toStdString());
  REQUIRE(p);
  CHECK(error.isEmpty());
  CHECK(p->suggested.sheetOrDataset == "/table");
  CHECK(p->names.size() == 2);
  CHECK(p->parts == std::vector<QString>{"/audio", "/filtered", "/small", "/table"});

  // One asked for says why it cannot be read
  Dataset::Recipe hint = p->suggested;
  hint.sheetOrDataset = QStringLiteral("/audio");
  CHECK_FALSE(reader.reprobe(path, hint, error));
  CHECK(error.contains("100000 columns"));
}

// Links that make a group its own descendant: each dataset once, by its
// shortest path, not once per turn (2^32 of them with two such links).
TEST_CASE("the datasets of an HDF5 file whose groups loop are listed once", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("loop.h5");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/run/x", std::vector<double>{1., 2.});
    f.createDataSet("/y", std::vector<double>{1., 2.});
    REQUIRE(H5Lcreate_hard(f.getId(), "/", f.getId(), "/run/up", H5P_DEFAULT, H5P_DEFAULT) >= 0);
    // Not a loop: the group by another name
    REQUIRE(H5Lcreate_soft("/run", f.getId(), "/last", H5P_DEFAULT, H5P_DEFAULT) >= 0);
  }
  QString error;
  CHECK(
      DataReader::listHDF5Datasets(path, error)
      == std::vector<QString>{"/last/x", "/run/x", "/y"});
}

// As the NetCDF reader: int64 exact over its range, uint64 past it the
// nearest float, not clipped.
TEST_CASE("HDF5: integers float32 does not hold are kept exactly", "[addons][hdf5][exact]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("ids.h5");
  constexpr int64_t big = 9'007'199'254'740'993;
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/ids", std::vector<int64_t>{1, 16'777'217, big, INT64_MAX});
    f.createDataSet("/u", std::vector<uint64_t>{1, 18'446'744'073'709'551'615u});
  }
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = "/ids";
  auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->columns[0].exact >= 0);
  CHECK(*t->exact(0, 0) == 1);
  CHECK(*t->exact(0, 1) == 16'777'217);
  CHECK(*t->exact(0, 2) == big);
  CHECK(*t->exact(0, 3) == INT64_MAX);

  r.sheetOrDataset = "/u";
  t = read(path, r, error);
  REQUIRE(t);
  CHECK(t->columns[0].exact == -1);
  CHECK(t->numeric(0, 1)[0] == float(18'446'744'073'709'551'615.));
}

// Written by a recorder just opened: no row yet, of a dimension that grows.
TEST_CASE("an HDF5 dataset without rows", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("new.h5");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    HighFive::DataSetCreateProps chunked;
    chunked.add(HighFive::Chunking({16, 3}));
    f.createDataSet<float>(
        "/log", HighFive::DataSpace({0, 3}, {HighFive::DataSpace::UNLIMITED, 3}), chunked);
  }
  DataReader::HDF5Reader reader;
  CHECK(reader.canStream());
  QString error;
  const auto p = reader.probe(path, error);
  INFO(error.toStdString());
  REQUIRE(p);
  CHECK(p->names.size() == 3);
  CHECK(p->preview.empty());
  for(const int tc : {-1, 0})
  {
    Dataset::Recipe r = p->suggested;
    r.timeColumn = tc;
    const auto t = read(path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    CHECK(t->rows == 0);
    CHECK(reader.memoryEstimate(path, r) == 0);
    CHECK_FALSE(reader.timeSpan(path, r));
  }
}
