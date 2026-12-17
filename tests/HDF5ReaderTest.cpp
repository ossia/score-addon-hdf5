// The HDF5 readers driven as the executor drives them: the update() of the file
// and path ports opens a dataset, then every tick reads from it. Ticks run on
// the execution thread, so neither a reader with nothing to read nor a read
// that HighFive refuses may stop it.
// Then the Dataset reader: a dataset of the file read whole into a table, on
// a worker thread, where a file it cannot read is an error and not a crash.

#include <DataReader/HDF5DataReader.hpp>
#include <DataReader/HDF5Reader.hpp>
#include <DataReader/HDF5Texture.hpp>

#include <ossia/math/safe_math.hpp>

#include <highfive/highfive.hpp>

#include <QFile>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace
{
//! A file with a dataset of no rows, one of rows, and datasets of text, which
//! no read into numbers converts
struct Fixture
{
  QTemporaryDir dir;
  std::string path = dir.filePath("readers.h5").toStdString();

  Fixture()
  {
    REQUIRE(dir.isValid());
    HighFive::File f{path, HighFive::File::Truncate};
    f.createDataSet<float>("/empty", HighFive::DataSpace({0, 2}));
    f.createDataSet("/rows", std::vector<std::vector<float>>{{1, 2}, {3, 4}, {5, 6}});
    f.createDataSet<std::string>("/text", HighFive::DataSpace({3, 1}));
    f.createDataSet<std::string>("/frames", HighFive::DataSpace({2, 2, 2, 3}));
  }

  //! What a reader's ports do when the file and the path are set
  template <typename Reader>
  void open(Reader& r, std::string dataset) const
  {
    r.inputs.h5.file.filename = path;
    r.inputs.h5.file.bytes = "hdf5";
    r.inputs.h5.update(r);
    r.inputs.accessor.value = std::move(dataset);
    r.inputs.accessor.update(r);
  }
};

halp::tick_musical tick()
{
  halp::tick_musical t;
  t.frames = 64;
  return t;
}
}

TEST_CASE("an HDF5 reader with no dataset ticks", "[addons][hdf5]")
{
  auto reader = std::make_unique<DataReader::HDF5_Reader1D>();
  REQUIRE_NOTHROW((*reader)(tick()));
  CHECK(reader->outputs.out.value.get_type() == ossia::val_type::NONE);

  auto texture = std::make_unique<DataReader::HDF5_TextureReader>();
  REQUIRE_NOTHROW((*texture)());
}

TEST_CASE("an empty HDF5 dataset is not opened", "[addons][hdf5]")
{
  const Fixture fx;
  auto reader = std::make_unique<DataReader::HDF5_Reader1D>();
  fx.open(*reader, "/empty");
  CHECK_FALSE(reader->dataset);
  REQUIRE_NOTHROW((*reader)(tick()));
  CHECK(reader->outputs.out.value.get_type() == ossia::val_type::NONE);

  auto texture = std::make_unique<DataReader::HDF5_TextureReader>();
  fx.open(*texture, "/empty");
  CHECK_FALSE(texture->dataset);
  REQUIRE_NOTHROW((*texture)());
}

TEST_CASE("the HDF5 reader outputs the row at its percentage", "[addons][hdf5]")
{
  const Fixture fx;
  auto reader = std::make_unique<DataReader::HDF5_Reader1D>();
  fx.open(*reader, "/rows");
  REQUIRE(reader->dataset);
  reader->inputs.percent.value = 0.5f;
  (*reader)(tick());
  const auto& out = reader->outputs.out.value;
  REQUIRE(out.get_type() == ossia::val_type::VEC2F);
  CHECK(out.get<ossia::vec2f>() == ossia::vec2f{3.f, 4.f});
}

TEST_CASE("a read HighFive throws on leaves the reader running", "[addons][hdf5]")
{
  const Fixture fx;
  {
    // What the readers are given: HighFive throws on reading it as numbers
    HighFive::File f{fx.path, HighFive::File::ReadOnly};
    float v{};
    CHECK_THROWS(f.getDataSet("/text").select({0, 0}, {1, 1}).read(v));
    std::vector<std::vector<std::vector<std::vector<double>>>> frame;
    CHECK_THROWS(f.getDataSet("/frames").select({0, 0, 0, 0}, {1, 2, 2, 3}).read(frame));
  }

  auto reader = std::make_unique<DataReader::HDF5_Reader1D>();
  fx.open(*reader, "/text");
  REQUIRE(reader->dataset);
  REQUIRE_NOTHROW((*reader)(tick()));
  CHECK(reader->outputs.out.value.get_type() == ossia::val_type::NONE);

  // And it reads again once given a dataset it can read
  fx.open(*reader, "/rows");
  (*reader)(tick());
  CHECK(reader->outputs.out.value.get_type() == ossia::val_type::VEC2F);

  auto texture = std::make_unique<DataReader::HDF5_TextureReader>();
  fx.open(*texture, "/frames");
  REQUIRE(texture->dataset);
  REQUIRE_NOTHROW((*texture)());
}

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
