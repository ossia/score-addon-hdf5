// The Dataset readers run on score's task pool: several files can be probed and
// read at once. An HDF5 library built without thread safety (the default of
// HDF5, and of the system packages of most distributions) must then never be
// entered by two threads at once.
//
// Built twice: against the add-on's HDF5 with the serialized path forced on,
// and, when the system has one, against a system HDF5 that is not thread-safe.

#include <DataReader/HDF5Reader.hpp>
#if defined(SCORE_HDF5_FORCE_SERIAL)
#include <DataReader/HDF5Serial.hpp>
#endif

#include <highfive/highfive.hpp>

#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace
{
constexpr int files = 4;
constexpr int threadsPerFile = 2;
constexpr int64_t rows = 140'000;
// More rows than one block of a read: a read gives way between its blocks
constexpr int64_t cols = 16;

float cell(int file, int64_t r, int64_t c)
{
  // Integers below 2^24: exact as float
  return float(file * 4'000'000 + r * cols + c);
}

void write(const std::string& path, int k)
{
  std::vector<float> data(std::size_t(rows * cols));
  for(int64_t r = 0; r < rows; r++)
    for(int64_t c = 0; c < cols; c++)
      data[std::size_t(r * cols + c)] = cell(k, r, c);
  HighFive::File f{path, HighFive::File::Truncate};
  auto ds = f.createDataSet<float>(
      "/data", HighFive::DataSpace({std::size_t(rows), std::size_t(cols)}));
  ds.write_raw(data.data());
  f.createDataSet("/other", std::vector<double>{1., 2., 3.});
}

//! Empty when the reads of file k all gave its exact contents
std::string check(const QString& path, int k)
{
  DataReader::HDF5Reader reader;
  for(int pass = 0; pass < 3; pass++)
  {
    QString error;
    auto p = reader.probe(path, error);
    if(!p || p->parts.size() != 2 || p->names.size() != std::size_t(cols))
      return "probe of file " + std::to_string(k) + ": " + error.toStdString();

    Dataset::Recipe r = p->suggested;
    r.maxRows = -1;
    r.sheetOrDataset = QStringLiteral("/data");
    r.timeColumn = 0;
    r.timeUnit = Dataset::TimeUnit::Seconds;
    if(!reader.reprobe(path, r, error))
      return "reprobe of file " + std::to_string(k) + ": " + error.toStdString();
    const auto span = reader.timeSpan(path, r);
    const auto first = int64_t(cell(k, 0, 0));
    const auto last = int64_t(cell(k, rows - 1, 0));
    if(!span || *span != (last - first) * 1'000'000'000)
      return "time span of file " + std::to_string(k);

    r.timeColumn = -1;
    Dataset::Progress progress;
    auto t = reader.read(path, r, progress, error);
    if(!t || t->rows != rows || t->columns.size() != std::size_t(cols))
      return "read of file " + std::to_string(k) + ": " + error.toStdString();
    for(int64_t row = 0; row < rows; row++)
      for(int64_t c = 0; c < cols; c++)
        if(t->numeric(std::size_t(c), row)[0] != cell(k, row, c))
          return "file " + std::to_string(k) + " differs at row " + std::to_string(row);
  }
  return {};
}
}

TEST_CASE("HDF5 files read at once from several threads", "[addons][hdf5]")
{
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  std::vector<QString> paths;
  for(int k = 0; k < files; k++)
  {
    paths.push_back(dir.filePath(QStringLiteral("f%1.h5").arg(k)));
    write(paths.back().toStdString(), k);
  }

#if defined(SCORE_HDF5_FORCE_SERIAL)
  REQUIRE_FALSE(DataReader::hdf5IsThreadSafe());
  const auto before = DataReader::detail::hdf5SerialStats();
#endif

  std::vector<std::string> results(files * threadsPerFile);
  std::atomic_int ready{};
  {
    std::vector<std::jthread> threads;
    threads.reserve(results.size());
    for(std::size_t i = 0; i < results.size(); i++)
      threads.emplace_back([&, i] {
        ready++;
        while(ready.load() < int(results.size()))
          std::this_thread::yield();
        results[i] = check(paths[i % files], int(i % files));
      });
  }

  for(std::size_t i = 0; i < results.size(); i++)
  {
    INFO("thread " << i);
    CHECK(results[i].empty());
    UNSCOPED_INFO(results[i]);
  }

#if defined(SCORE_HDF5_FORCE_SERIAL)
  const auto after = DataReader::detail::hdf5SerialStats();
  // Every probe, reprobe, time span and read went through the executor, and a
  // read gave way between its blocks
  CHECK(after.acquisitions - before.acquisitions >= files * threadsPerFile * 3 * 4);
  CHECK(after.yields > before.yields);
  CHECK(after.maxHolders == 1);
#endif
}
