// The NetCDF-4 reader on files written by the netCDF library (tests/data, made
// by generate_netcdf.py there): variables and their coordinates, the CF
// conventions, CF time units, and the files it refuses.

#include <DataReader/NetCDFReader.hpp>
#include <Dataset/Readers/MappedFile.hpp>
#include <Dataset/Units.hpp>
#include <ossia/network/dataspace/dataspace_visitors.hpp>

#include "NetCDFTestFile.hpp"

#include <ossia/math/safe_math.hpp>

#include <QFile>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace DataReader;

namespace
{
QString fixture(const char* name)
{
  return QStringLiteral(NETCDF_FIXTURES "/") + QString::fromUtf8(name);
}

Dataset::TablePtr read(const QString& path, Dataset::Recipe r, QString& error)
{
  NetCDFReader reader;
  r.format = reader.format();
  Dataset::Progress progress;
  return reader.read(path, r, progress, error);
}

//! Numbers of a column, NaN as -999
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

constexpr int64_t hour = 3'600'000'000'000;
// 2024-01-01T00:00:00Z
constexpr int64_t t2024 = 1'704'067'200'000'000'000;
}

TEST_CASE("CF time units", "[addons][netcdf]")
{
  auto u = parseCFTimeUnit("hours since 2024-01-01 00:00:00", "standard");
  REQUIRE(u);
  CHECK(u->unitNs == hour);
  CHECK(u->epochNs == t2024);

  u = parseCFTimeUnit("days since 1970-1-1", "");
  REQUIRE(u);
  CHECK(u->unitNs == 24 * hour);
  CHECK(u->epochNs == 0);

  u = parseCFTimeUnit("seconds since 1970-01-01T00:00:10Z", "proleptic_gregorian");
  REQUIRE(u);
  CHECK(u->epochNs == 10'000'000'000);
  u = parseCFTimeUnit("minutes since 2024-01-01 01:00:00 +01:00", "Gregorian");
  REQUIRE(u);
  CHECK(u->epochNs == t2024);
  u = parseCFTimeUnit("milliseconds since 2024-01-01 00:00:00.5 UTC", "gregorian");
  REQUIRE(u);
  CHECK(u->epochNs == t2024 + 500'000'000);

  // Other calendars, and what is not a time
  CHECK_FALSE(parseCFTimeUnit("days since 2000-01-01", "noleap"));
  CHECK_FALSE(parseCFTimeUnit("days since 2000-01-01", "360_day"));
  CHECK_FALSE(parseCFTimeUnit("m/s", ""));
  CHECK_FALSE(parseCFTimeUnit("furlongs since 2000-01-01", ""));
  CHECK_FALSE(parseCFTimeUnit("days since yesterday", ""));
}

TEST_CASE("NetCDF variables: coordinates are not listed", "[addons][netcdf]")
{
  QString error;
  CHECK(
      listNetCDFVariables(fixture("weather.nc"), error)
      == std::vector<QString>{"/count", "/sub/pressure", "/temp", "/wind"});

  NetCDFReader reader;
  CHECK(reader.extensions().contains("nc"));
  auto p = reader.probe(fixture("weather.nc"), error);
  INFO(error.toStdString());
  REQUIRE(p);
  CHECK(p->suggested.format == "netcdf");
  CHECK(p->parts.size() == 4);
  // What each holds, for the user choosing one; the first by path suggested
  CHECK(
      p->partDetails
      == std::vector<QString>{
          "6 rows, int32", "6 rows, float64", "6 rows, int16", "6 rows × 3 columns, float32"});
  CHECK(p->suggested.sheetOrDataset == "/count");
  // The time coordinate first, a date: the time column, without asking
  REQUIRE(p->names.size() == 2);
  CHECK(p->names[0] == "time");
  CHECK(p->names[1] == "count");
  CHECK(p->preview[1][0] == "2024-01-01T01:00:00Z");
  CHECK(p->suggested.timeColumn == 0);
  CHECK(p->suggested.timeUnit == Dataset::TimeUnit::EpochNanoseconds);
  CHECK_FALSE(p->timeUnitAmbiguous);

  Dataset::Recipe hint;
  hint.sheetOrDataset = "/wind";
  p = reader.reprobe(fixture("weather.nc"), hint, error);
  REQUIRE(p);
  CHECK(p->suggested.sheetOrDataset == "/wind");
  CHECK(p->names == std::vector<std::string>{"time", "wind_0 (m/s)", "wind_1 (m/s)", "wind_2 (m/s)"});
}

TEST_CASE("NetCDF: scale, offset, fill value and valid range", "[addons][netcdf]")
{
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = "/temp";
  r.timeColumn = 0;
  auto t = read(fixture("weather.nc"), r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->valid());
  REQUIRE(t->rows == 6);
  // Hours since 2024-01-01: dates
  REQUIRE(t->time.size() == 6);
  CHECK(t->time[0] == t2024);
  CHECK(t->time[5] == t2024 + 5 * hour);
  REQUIRE(t->columns.size() == 1);
  CHECK(t->columns[0].name == "temp");
  CHECK(t->columns[0].unit == "degC");
  CHECK(t->columns[0].type == ossia::val_type::FLOAT);
  // 0, 100, fill, 250, 500, 30000 (beyond the valid range) packed by 0.01 + 20
  const auto v = column(*t, 0);
  REQUIRE(v.size() == 6);
  CHECK(v[0] == 20.f);
  CHECK(std::abs(v[1] - 21.f) < 1e-5f);
  CHECK(v[2] == -999.f);
  CHECK(std::abs(v[3] - 22.5f) < 1e-5f);
  CHECK(v[4] == 25.f);
  CHECK(v[5] == -999.f);
  CHECK(t->columns[0].nonFinite == 2);

  NetCDFReader reader;
  CHECK(reader.timeSpan(fixture("weather.nc"), r) == 5 * hour);
}

TEST_CASE("NetCDF: two dimensions, missing_value and valid_min", "[addons][netcdf]")
{
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = "/wind";
  r.timeColumn = 0;
  auto t = read(fixture("weather.nc"), r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->columns.size() == 3);
  CHECK(t->columns[1].name == "wind_1");
  CHECK(t->columns[1].unit == "m/s");
  CHECK(column(*t, 0) == std::vector<float>{0.f, 1.f, 2.f, 3.f, 4.f, 5.f});
  CHECK(column(*t, 1) == std::vector<float>{0.5f, 1.5f, 2.5f, 3.5f, -999.f, 5.5f});
  CHECK(column(*t, 2) == std::vector<float>(6, -999.f));

  // Integers stay integers; a group's variable finds its coordinate above
  r.sheetOrDataset = "/count";
  t = read(fixture("weather.nc"), r, error);
  REQUIRE(t);
  CHECK(t->columns[0].type == ossia::val_type::INT);
  CHECK(t->value(0, 3) == ossia::value{30});
  r.sheetOrDataset = "/sub/pressure";
  t = read(fixture("weather.nc"), r, error);
  REQUIRE(t);
  CHECK(t->time.size() == 6);
  CHECK(t->columns[0].unit == "hPa");
  CHECK(column(*t, 0)[5] == 1005.f);

  // Columns chosen, the coordinate among them as text, no time
  r.sheetOrDataset = "/wind";
  r.timeColumn = -1;
  r.columns = {0, 2};
  r.rate = 2.;
  t = read(fixture("weather.nc"), r, error);
  REQUIRE(t);
  CHECK(t->time.empty());
  REQUIRE(t->columns.size() == 2);
  CHECK(t->columns[0].name == "time");
  CHECK(t->any(0, 2) == ossia::value{std::string("2024-01-01T02:00:00Z")});
  CHECK(t->columns[1].name == "wind_1");
}

TEST_CASE("NetCDF: exact integer epochs, other calendars, files it refuses", "[addons][netcdf]")
{
  QString error;
  Dataset::Recipe r;
  r.timeColumn = 0;
  auto t = read(fixture("epoch.nc"), r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->time.size() == 3);
  CHECK(t->time[0] == 1'700'000'000'000'000'000);
  CHECK(t->time[2] - t->time[0] == 20'000'000'000);

  // A calendar of 365 days: numbers, not dates
  NetCDFReader reader;
  auto p = reader.probe(fixture("noleap.nc"), error);
  REQUIRE(p);
  CHECK(p->names[0] == "time (days since 2000-01-01)");
  CHECK(p->preview[1][0] == "31");
  r = {};
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::Seconds;
  t = read(fixture("noleap.nc"), r, error);
  REQUIRE(t);
  CHECK(t->time[1] == 31'000'000'000);

  // NetCDF-3: a clear error
  error.clear();
  CHECK_FALSE(reader.probe(fixture("classic.nc"), error));
  CHECK(error.contains("NetCDF-3"));
  error.clear();
  CHECK_FALSE(read(fixture("classic.nc"), {}, error));
  CHECK(error.contains("NetCDF-3"));

  // Not a variable of the file, a variable of three dimensions
  r = {};
  r.sheetOrDataset = "/nothing";
  error.clear();
  CHECK_FALSE(read(fixture("weather.nc"), r, error));
  CHECK_FALSE(error.isEmpty());
  r.sheetOrDataset = "/field";
  error.clear();
  CHECK_FALSE(read(fixture("weather.nc"), r, error));
  CHECK(error.contains("3 dimensions"));
}

TEST_CASE("NetCDF: truncated and damaged files are errors", "[addons][netcdf]")
{
  QFile in{fixture("weather.nc")};
  REQUIRE(in.open(QIODevice::ReadOnly));
  const QByteArray good = in.readAll();
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("damaged.nc");

  auto write = [&](const QByteArray& bytes) {
    QFile out{path};
    REQUIRE(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(out.write(bytes) == bytes.size());
  };

  NetCDFReader reader;
  int failures = 0;
  for(qsizetype len = 0; len < good.size(); len += 1 + good.size() / 41)
  {
    write(good.left(len));
    QString error;
    Dataset::Recipe r;
    r.sheetOrDataset = "/wind";
    r.timeColumn = 0;
    Dataset::Progress progress;
    auto t = reader.read(path, r, progress, error);
    if(!t)
    {
      CHECK_FALSE(error.isEmpty());
      failures++;
    }
    reader.probe(path, error);
  }
  CHECK(failures > 0);

  QByteArray bad = good;
  for(qsizetype i = 0; i < good.size(); i += 1 + good.size() / 97)
  {
    bad[i] = char(bad[i] ^ 0x5a);
    write(bad);
    QString error;
    Dataset::Progress progress;
    auto t = reader.read(path, {}, progress, error);
    CHECK((t || !error.isEmpty()));
    bad[i] = good[i];
  }
}

TEST_CASE("NetCDF: attributes in UTF-8, as h5netcdf and xarray write them", "[addons][netcdf]")
{
  // HDF5 converts no text between ASCII and UTF-8: the units, the calendar
  // and the dimension scales were not read from such files
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("utf8.nc");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    auto t = f.createDataSet("/time", std::vector<double>{0, 1, 2});
    t.createAttribute<std::string>("units", std::string("hours since 2024-01-01"));
    t.createAttribute<std::string>("calendar", std::string("proleptic_gregorian"));
    auto v = f.createDataSet("/v", std::vector<float>{1.5f, 2.5f, 3.5f});
    v.createAttribute<std::string>("units", std::string("°C"));
    DataReader::test::attachScale(f, v, t, "/time", 1);
  }
  QString error;
  CHECK(listNetCDFVariables(path, error) == std::vector<QString>{"/v"});

  Dataset::Recipe r;
  r.sheetOrDataset = "/v";
  r.timeColumn = 0;
  auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->rows == 3);
  CHECK(t->time[0] == t2024);
  CHECK(t->time[2] == t2024 + 2 * hour);
  REQUIRE(t->columns.size() == 1);
  CHECK(t->columns[0].unit == "°C");
}

TEST_CASE("NetCDF: CF units become the ossia units of the outlets", "[addons][netcdf][units]")
{
  // UDUNITS spellings: what CF files hold, mapped where ossia has the unit
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("cf_units.nc");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    // A time coordinate each: a scale is attached once
    const auto variable = [&](std::string name, const char* units, const char* standard) {
      const std::string time = "/time" + name.substr(1);
      auto t = f.createDataSet(time, std::vector<double>{0, 1, 2});
      t.createAttribute<std::string>("units", std::string("hours since 2024-01-01"));
      auto v = f.createDataSet(name, std::vector<float>{1.f, 2.f, 3.f});
      v.createAttribute<std::string>("units", std::string(units));
      v.createAttribute<std::string>("standard_name", std::string(standard));
      DataReader::test::attachScale(f, v, t, time, 1);
    };
    variable("/wind", "m s-1", "wind_speed");
    variable("/lat", "degrees_north", "latitude");
    variable("/dir", "degree", "wind_from_direction");
    variable("/temp", "K", "air_temperature");
    variable("/rh", "1", "relative_humidity");
  }

  struct Case
  {
    const char* variable;
    const char* text;
    const char* unit;
  };
  const Case cases[]{
      {"/wind", "m s-1", "speed.m/s"},
      {"/lat", "degrees_north", "angle.degree"},
      {"/dir", "degree", "angle.degree"},
      {"/temp", "K", ""},
      {"/rh", "1", ""},
  };
  for(const auto& c : cases)
  {
    INFO(c.variable);
    QString error;
    Dataset::Recipe r;
    r.sheetOrDataset = c.variable;
    r.timeColumn = 0;
    auto t = read(path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    REQUIRE(t->columns.size() == 1);
    // The text of the file is kept; the outlet declares the ossia unit
    CHECK(t->columns[0].unit == c.text);
    {
      const auto u = Dataset::columnUnit(t->columns[0]);
      CHECK((u ? std::string{ossia::get_pretty_unit_text(u)} : std::string{}) == c.unit);
      // Shown as the user writes it: the ossia unit without its dataspace
      CHECK(
          Dataset::unitLabel(t->columns[0].unit)
          == (u ? Dataset::prettyUnit(u) : QString::fromUtf8(c.text)));
      if(u)
        CHECK_FALSE(Dataset::unitLabel(t->columns[0].unit).contains('.'));
    }
  }

  // The columns of a vector variable each have its unit: m/s in weather.nc
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = "/wind";
  r.timeColumn = 0;
  auto t = read(fixture("weather.nc"), r, error);
  REQUIRE(t);
  REQUIRE(t->columns.size() == 3);
  for(const auto& c : t->columns)
    CHECK(ossia::get_pretty_unit_text(Dataset::columnUnit(c)) == "speed.m/s");
}

// A variable of two columns along a time coordinate: its first column, used
// as the time, is not in time order (10000 values a millisecond apart, the
// middle one at 100 s), the coordinate is. The span of either is that of the
// table read.
TEST_CASE("NetCDF: the time span of a column not in time order", "[addons][netcdf]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("unsorted.nc");
  constexpr int64_t n = 10000;
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    std::vector<double> times(n);
    std::vector<std::vector<double>> rows(n, std::vector<double>(2));
    for(int64_t i = 0; i < n; i++)
    {
      times[i] = double(i);
      rows[i][0] = i == n / 2 ? 100. : double(i) * 0.001;
      rows[i][1] = double(i);
    }
    auto time = f.createDataSet("/time", times);
    auto var = f.createDataSet("/v", rows);
    test::attachScale(f, var, time, "/time", 2);
  }
  NetCDFReader reader;
  Dataset::Recipe r;
  r.sheetOrDataset = "/v";
  r.timeUnit = Dataset::TimeUnit::Seconds;
  for(const auto& [column, span] : {std::pair{1, int64_t(100'000'000'000)},
                                    std::pair{0, int64_t(n - 1) * 1'000'000'000}})
  {
    INFO("time column " << column);
    r.timeColumn = column;
    QString error;
    const auto t = read(path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    REQUIRE(t->time.size() == std::size_t(n));
    const auto [lo, hi] = std::minmax_element(t->time.begin(), t->time.end());
    CHECK(*hi - *lo == span);
    CHECK(reader.timeSpan(path, r) == std::optional<int64_t>{span});
  }

  // As stored, the first column of the variable (after the coordinate) as
  // the time: the rows in their order, those after the 100 s one playing at
  // it; streamed alike, without a sort
  r.timeColumn = 1;
  r.order = Dataset::RowOrder::AsStored;
  QString error;
  const auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->rows == n);
  CHECK(t->time[n / 2] == 100'000'000'000);
  CHECK(t->time[n / 2 + 1] == 100'000'000'000);
  CHECK(t->time[n - 1] == 100'000'000'000);
  CHECK(t->time[n / 2 - 1] == int64_t(n / 2 - 1) * 1'000'000);
  CHECK(t->numeric(1, n / 2 + 1)[0] == float(n / 2 + 1));
  r.format = reader.format();
  reader.blockRows = 1000;
  Dataset::Progress p;
  const auto s = reader.openStream(path, r, p, error);
  INFO(error.toStdString());
  REQUIRE(s);
  CHECK(s->schema.time == t->time);
  r.order = Dataset::RowOrder::Sorted;
  CHECK(!reader.openStream(path, r, p, error));
}

// Two times that each fit in int64 nanoseconds can be more than 2^63 apart:
// the span is not known rather than wrapped around.
TEST_CASE("NetCDF: the time span of times further apart than int64 holds", "[addons][netcdf]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("far.nc");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet(
        "/v", std::vector<std::vector<int64_t>>{
                  {1, -5'000'000'000'000'000'000}, {2, 5'000'000'000'000'000'000}});
  }
  NetCDFReader reader;
  Dataset::Recipe r;
  r.sheetOrDataset = "/v";
  r.timeColumn = 1;
  r.timeUnit = Dataset::TimeUnit::Nanoseconds;
  CHECK_FALSE(reader.timeSpan(path, r));
}

TEST_CASE("NetCDF: a column of integers as the time is exact", "[addons][netcdf]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("int64time.nc");
  // Nanoseconds that a double does not tell apart
  constexpr int64_t base = 1'700'000'000'000'000'000;
  const std::vector<int64_t> stamps{base + 3, base, base + 1};
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    std::vector<std::vector<int64_t>> rows;
    for(std::size_t i = 0; i < stamps.size(); i++)
      rows.push_back({int64_t(i), stamps[i]});
    f.createDataSet("/v", rows);
    f.createDataSet("/stamps", stamps);
  }
  NetCDFReader reader;
  Dataset::Recipe r;
  r.timeUnit = Dataset::TimeUnit::EpochNanoseconds;
  for(const auto& [variable, column] : {std::pair{"/v", 1}, std::pair{"/stamps", 0}})
  {
    INFO(variable);
    r.sheetOrDataset = variable;
    r.timeColumn = column;
    QString error;
    const auto t = read(path, r, error);
    INFO(error.toStdString());
    REQUIRE(t);
    CHECK(std::vector<int64_t>(t->time.begin(), t->time.end())
          == std::vector<int64_t>{base, base + 1, base + 3});
    CHECK(reader.timeSpan(path, r) == std::optional<int64_t>{3});
  }
}

// A NetCDF-4 variable of 2^61 rows of which none is written, as a chunked
// HDF5 dataset: its estimate is past the budget, read whole it is refused
// before anything is reserved; one of 4 Mi rows reads.
TEST_CASE("NetCDF: a variable that says it holds more than the memory budget", "[addons][netcdf][limits]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("huge.nc");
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

  NetCDFReader reader;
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

// Integers past float32 keep an int64 each too: 12 bytes a value, not 4
TEST_CASE(
    "NetCDF: a variable of large integers counts their exact values",
    "[addons][netcdf][limits]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("ids.nc");
  constexpr int64_t rows = int64_t(1) << 20;
  {
    std::vector<int64_t> ids(static_cast<std::size_t>(rows));
    for(int64_t i = 0; i < rows; i++)
      ids[std::size_t(i)] = (int64_t(1) << 40) + i;
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet("/ids", ids);
  }

  NetCDFReader reader;
  Dataset::Recipe r;
  r.format = reader.format();
  r.sheetOrDataset = "/ids";
  r.timeColumn = -1;
  CHECK(reader.memoryEstimate(path, r) == rows * 12);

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

// A coordinate of dates that is a column is a text in each row: counted
TEST_CASE(
    "NetCDF: the dates of a coordinate column count their text",
    "[addons][netcdf][limits]")
{
  NetCDFReader reader;
  Dataset::Recipe r;
  r.format = reader.format();
  r.sheetOrDataset = "/wind";
  r.timeColumn = -1;
  const QString path = fixture("deflate.nc");
  QString error;
  const auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->rows > 0);
  REQUIRE(!t->columns.empty());
  CHECK(t->columns[0].type == ossia::val_type::STRING);
  const int64_t estimate = reader.memoryEstimate(path, r);
  INFO("estimate " << estimate);
  CHECK(estimate >= t->rows * int64_t(sizeof(ossia::value) + 32));
}

TEST_CASE("NetCDF: variables compressed with deflate", "[addons][netcdf]")
{
  // The compression netCDF applies with zlib=True / _DeflateLevel
  CHECK(H5Zfilter_avail(H5Z_FILTER_DEFLATE) > 0);

  // wind: shuffle and deflate 5; count: deflate 9 (deflate.cdl)
  QString error;
  Dataset::Recipe r;
  r.sheetOrDataset = "/wind";
  r.timeColumn = 0;
  auto t = read(fixture("deflate.nc"), r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->columns.size() == 3);
  CHECK(t->time[5] == t2024 + 5 * hour);
  CHECK(column(*t, 0) == std::vector<float>{0.f, 1.f, 2.f, 3.f, 4.f, 5.f});
  CHECK(column(*t, 1) == std::vector<float>{0.5f, 1.5f, 2.5f, 3.5f, 4.5f, 5.5f});
  CHECK(column(*t, 2) == std::vector<float>{1.f, 2.f, 3.f, 4.f, 5.f, 6.f});

  r.sheetOrDataset = "/count";
  t = read(fixture("deflate.nc"), r, error);
  REQUIRE(t);
  CHECK(t->value(0, 3) == ossia::value{30});

  NetCDFReader reader;
  auto p = reader.probe(fixture("deflate.nc"), error);
  REQUIRE(p);
  CHECK(reader.timeSpan(fixture("deflate.nc"), r) == 5 * hour);
}

// Integers float32 does not hold, as ids or past 2^53 where a double does not
// hold them either, are read as integers and kept exactly
// (Table::exactBlocks), read whole and played from the file; unsigned 64-bit
// ones past int64 stay floats, not clipped.
TEST_CASE("NetCDF: integers float32 does not hold are kept exactly", "[addons][netcdf][exact]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("ids.nc");
  constexpr int64_t n = 3000;
  // The first ids are small: blocks of those have no exact values
  const auto idOf = [](int64_t i) -> int64_t { return i < 1000 ? i : 1'539'435'366 + i; };
  const auto bigOf = [](int64_t i) -> int64_t { return 9'007'199'254'740'993 + 2 * i; };
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    std::vector<std::vector<int64_t>> rows;
    rows.reserve(n);
    for(int64_t i = 0; i < n; i++)
      rows.push_back({i, idOf(i), bigOf(i)});
    f.createDataSet("/v", rows);
    f.createDataSet("/u", std::vector<uint64_t>{1, 9'223'372'036'854'775'813u});
  }
  NetCDFReader reader;
  Dataset::Recipe r;
  r.format = reader.format();
  r.sheetOrDataset = "/v";
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::Milliseconds;

  const auto check = [&](const Dataset::Table& t, int64_t first, int64_t count) {
    REQUIRE(t.columns.size() == 2);
    REQUIRE(t.columns[0].exact >= 0);
    REQUIRE(t.columns[1].exact >= 0);
    CHECK(t.columns[0].type == ossia::val_type::INT);
    for(int64_t i = 0; i < count; i++)
    {
      INFO("row " << first + i);
      REQUIRE(t.exact(0, i));
      CHECK(*t.exact(0, i) == idOf(first + i));
      CHECK(*t.exact(1, i) == bigOf(first + i));
    }
    // float32 makes the two ids one number
    if(first <= 1000 && first + count > 1001)
      CHECK(t.numeric(0, 1000 - first)[0] == t.numeric(0, 1001 - first)[0]);
  };

  QString error;
  const auto whole = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(whole);
  REQUIRE(whole->rows == n);
  check(*whole, 0, n);
  CHECK(whole->value(0, 1001) == ossia::value{int32_t(idOf(1001))});

  // Played from the file, by blocks of 500 rows
  reader.blockRows = 500;
  Dataset::Progress p;
  const auto s = reader.openStream(path, r, p, error);
  REQUIRE(s);
  REQUIRE(s->schema.columns[0].exact >= 0);
  Dataset::Table chunk;
  REQUIRE(s->source->read(0, n, chunk, error));
  check(chunk, 0, n);
  REQUIRE(s->source->read(990, 20, chunk, error));
  check(chunk, 990, 20);

  // Unsigned past int64: the nearest float, not clipped to int64
  r.sheetOrDataset = "/u";
  r.timeColumn = -1;
  const auto u = read(path, r, error);
  REQUIRE(u);
  CHECK(u->columns[0].exact == -1);
  CHECK(u->numeric(0, 1)[0] == float(9'223'372'036'854'775'813.));
}

namespace
{
//! /v, float32, with the attributes `set` gives it, and nothing else
template <typename T, typename F>
Dataset::TablePtr oneVariable(const std::vector<T>& values, F&& set)
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("v.nc");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    auto v = f.createDataSet("/v", values);
    set(v);
  }
  Dataset::Recipe r;
  r.sheetOrDataset = "/v";
  QString error;
  auto t = read(path, r, error);
  INFO(error.toStdString());
  REQUIRE(t);
  REQUIRE(t->columns.size() == 1);
  return t;
}
}

// Attributes are often doubles whatever the type of the variable: 1e20 in
// float32 is not 1e20.
TEST_CASE("NetCDF: missing and valid values as doubles on float32 data", "[addons][netcdf]")
{
  const auto missing = oneVariable(std::vector<float>{1.f, 1e20f, 3.f}, [](auto& v) {
    v.template createAttribute<double>("missing_value", 1e20);
  });
  CHECK(column(*missing, 0) == std::vector<float>{1.f, -999.f, 3.f});

  const auto fill = oneVariable(std::vector<float>{1.f, -9999.9f, 3.f}, [](auto& v) {
    v.template createAttribute<double>("_FillValue", -9999.9);
  });
  CHECK(column(*fill, 0) == std::vector<float>{1.f, -999.f, 3.f});

  // The bounds are valid values: 0.1 in float32 is more than 0.1
  const auto valid = oneVariable(std::vector<float>{0.1f, 0.05f, 0.7f, 0.8f}, [](auto& v) {
    v.template createAttribute<double>("valid_min", 0.05);
    v.template createAttribute<double>("valid_max", 0.7);
  });
  CHECK(column(*valid, 0) == std::vector<float>{0.1f, 0.05f, 0.7f, -999.f});
}

// The convention of netCDF-Java for unsigned data in a signed type, which
// NetCDF-3 and its descendants (GOES-R) use.
TEST_CASE("NetCDF: _Unsigned integers", "[addons][netcdf]")
{
  const auto packed = oneVariable(std::vector<int16_t>{100, -25536, -1, -2}, [](auto& v) {
    v.template createAttribute<std::string>("_Unsigned", std::string("true"));
    v.template createAttribute<int16_t>("_FillValue", int16_t(-1));
    v.template createAttribute<std::vector<int16_t>>(
        "valid_range", std::vector<int16_t>{0, -3});
    v.template createAttribute<double>("scale_factor", 0.5);
  });
  // 40000 × 0.5; the fill value; 65534, past the valid 65533
  CHECK(column(*packed, 0) == std::vector<float>{50.f, 20000.f, -999.f, -999.f});

  const auto bytes = oneVariable(std::vector<int8_t>{1, -56}, [](auto& v) {
    v.template createAttribute<std::string>("_Unsigned", std::string("true"));
  });
  CHECK(bytes->columns[0].type == ossia::val_type::INT);
  CHECK(bytes->value(0, 1) == ossia::value{200});

  const auto ids = oneVariable(std::vector<int32_t>{1, -2}, [](auto& v) {
    v.template createAttribute<std::string>("_Unsigned", std::string("true"));
    v.template createAttribute<int32_t>("_FillValue", int32_t(-1));
  });
  REQUIRE(ids->columns[0].exact >= 0);
  CHECK(*ids->exact(0, 1) == 4'294'967'294);

  // The other way, on an unsigned type
  const auto sign = oneVariable(std::vector<uint8_t>{1, 200}, [](auto& v) {
    v.template createAttribute<std::string>("_Unsigned", std::string("false"));
  });
  CHECK(column(*sign, 0) == std::vector<float>{1.f, -56.f});
}

// An epoch out of the range of int64 nanoseconds, the dates in it: weather
// reanalyses count from the year 1.
TEST_CASE("NetCDF: times counted from the year 1", "[addons][netcdf]")
{
  const auto timed = [](const std::string& units, const std::string& calendar, auto values) {
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath("t.nc");
    {
      HighFive::File f{path.toStdString(), HighFive::File::Truncate};
      auto time = f.createDataSet("/time", values);
      time.template createAttribute<std::string>("units", units);
      if(!calendar.empty())
        time.template createAttribute<std::string>("calendar", calendar);
      auto v = f.createDataSet("/v", std::vector<float>(values.size(), 1.f));
      test::attachScale(f, v, time, "/time", 1);
    }
    Dataset::Recipe r;
    r.sheetOrDataset = "/v";
    r.timeColumn = 0;
    QString error;
    const auto t = read(path, r, error);
    INFO(units << ' ' << calendar << ": " << error.toStdString());
    REQUIRE(t);
    NetCDFReader reader;
    CHECK(reader.timeSpan(path, r) == t->time.back() - t->time.front());
    return std::vector<int64_t>(t->time.begin(), t->time.end());
  };
  constexpr int64_t day = 24 * hour;
  // date.toordinal() - 1 of 2024-01-01
  constexpr int64_t days = 738885;
  CHECK(
      timed("days since 0001-01-01", "proleptic_gregorian", std::vector<int64_t>{days, days + 1})
      == std::vector<int64_t>{t2024, t2024 + day});
  CHECK(
      timed(
          "hours since 0001-01-01 00:00:00", "proleptic_gregorian",
          std::vector<double>{days * 24., days * 24. + 1.5})
      == std::vector<int64_t>{t2024, t2024 + hour + hour / 2});
  // The standard calendar is the Julian one before 1582-10-15: two days more
  // from the year 1, as in the NCEP files
  CHECK(
      timed("hours since 1-1-1 00:00:0.0", "", std::vector<double>{(days + 2) * 24.})
      == std::vector<int64_t>{t2024});
  CHECK(
      timed("days since 1582-10-04", "gregorian", std::vector<int64_t>{161151})
      == std::vector<int64_t>{t2024});
  CHECK(
      timed("days since 1582-10-15", "gregorian", std::vector<int64_t>{161150})
      == std::vector<int64_t>{t2024});
}

// The first by path may be one that cannot be read as a table: an
// unstructured grid, a column per cell.
TEST_CASE("NetCDF: a first variable of too many columns, and groups that loop", "[addons][netcdf]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("grid.nc");
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    f.createDataSet<float>("/a", HighFive::DataSpace({2, 70000}));
    f.createDataSet("/b", std::vector<float>{1.f, 2.f});
    REQUIRE(H5Lcreate_hard(f.getId(), "/", f.getId(), "/up", H5P_DEFAULT, H5P_DEFAULT) >= 0);
  }
  QString error;
  CHECK(listNetCDFVariables(path, error) == std::vector<QString>{"/a", "/b"});
  NetCDFReader reader;
  const auto p = reader.probe(path, error);
  INFO(error.toStdString());
  REQUIRE(p);
  CHECK(p->suggested.sheetOrDataset == "/b");
  CHECK(p->parts == std::vector<QString>{"/a", "/b"});
}

// netCDF grows the variables of an unlimited dimension one by one: a writer
// that stopped leaves them of different lengths.
TEST_CASE("NetCDF: a time coordinate longer or shorter than its variable", "[addons][netcdf]")
{
  for(const int times : {5, 2})
  {
    INFO(times << " times for 3 rows");
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath("cut.nc");
    {
      HighFive::File f{path.toStdString(), HighFive::File::Truncate};
      std::vector<int64_t> hours;
      for(int i = 0; i < times; i++)
        hours.push_back(i);
      auto time = f.createDataSet("/time", hours);
      time.createAttribute<std::string>("units", std::string("hours since 2024-01-01"));
      auto v = f.createDataSet("/v", std::vector<float>{1.f, 2.f, 3.f});
      test::attachScale(f, v, time, "/time", 1);
    }
    NetCDFReader reader;
    QString error;
    const auto p = reader.probe(path, error);
    REQUIRE(p);
    REQUIRE(p->names == std::vector<std::string>{"time", "v"});
    CHECK(p->suggested.timeColumn == 0);
    const auto t = read(path, p->suggested, error);
    INFO(error.toStdString());
    REQUIRE(t);
    // A row without a time is not read
    REQUIRE(t->rows == std::min(times, 3));
    CHECK(t->time[1] == t2024 + hour);
    CHECK(column(*t, 0)[1] == 2.f);
    CHECK(reader.timeSpan(path, p->suggested) == (t->rows - 1) * hour);
  }
}

// CF asks for monotonic coordinates; the span is that of the table read all
// the same.
TEST_CASE("NetCDF: the time span of a coordinate not in time order", "[addons][netcdf]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  const QString path = dir.filePath("jump.nc");
  constexpr int64_t n = 200000;
  {
    HighFive::File f{path.toStdString(), HighFive::File::Truncate};
    std::vector<double> times(n);
    for(int64_t i = 0; i < n; i++)
      times[i] = i == n / 2 ? 1e6 : double(i);
    auto time = f.createDataSet("/time", times);
    auto v = f.createDataSet("/v", std::vector<float>(n, 1.f));
    test::attachScale(f, v, time, "/time", 1);
  }
  Dataset::Recipe r;
  r.sheetOrDataset = "/v";
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::Seconds;
  CHECK(NetCDFReader{}.timeSpan(path, r) == 1'000'000 * int64_t(1'000'000'000));
}
