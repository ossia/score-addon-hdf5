#include "HDF5Reader.hpp"

#include <Dataset/Readers/Columnar.hpp>
#include <DataReader/HDF5Walk.hpp>
#include <DataReader/HDF5Serial.hpp>
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <QFile>
#include <QObject>

#include <algorithm>
#include <cmath>
#include <new>
#include <utility>

namespace DataReader
{
namespace
{
using Dataset::detail::ColumnarTable;
//! More columns are not a table
constexpr int64_t maxPartColumns = 65536;

std::string encodePath(const QString& path)
{
  return QFile::encodeName(path).toStdString();
}

bool isNumeric(const HighFive::DataType& t)
{
  const auto c = t.getClass();
  return c == HighFive::DataTypeClass::Integer || c == HighFive::DataTypeClass::Float;
}

template <typename Node>
void walk(const Node& node, const std::string& prefix, std::vector<QString>& out, int depth)
{
  if(depth > HDF5GroupPath::maxDepth)
    return;
  for(const auto& name : node.listObjectNames())
  {
    const std::string path = prefix + "/" + name;
    try
    {
      switch(node.getObjectType(name))
      {
        case HighFive::ObjectType::Group:
          walk(node.getGroup(name), path, out, depth + 1);
          break;
        case HighFive::ObjectType::Dataset: {
          const auto ds = node.getDataSet(name);
          const auto dims = ds.getDimensions().size();
          if((dims == 1 || dims == 2) && isNumeric(ds.getDataType()))
            out.push_back(QString::fromStdString(path));
          break;
        }
        default:
          break;
      }
    }
    catch(const std::exception&)
    {
      // A dangling or external link: not a table of this file
    }
  }
}

std::vector<QString> listDatasets(const HighFive::File& f, QString& error)
{
  std::vector<QString> res;
  walk(f, std::string{}, res, 0);
  if(res.empty())
    error = QObject::tr("The file has no dataset of numbers in one or two dimensions");
  return res;
}

//! A dataset that reads as a table
struct Opened
{
  HighFive::DataSet ds;
  int64_t rows{};
  int64_t cols{};
  bool twoD{};
  bool integral{};
  //! Unsigned integers of 64 bits: more than int64 holds
  bool wide{};
  std::string name;
};

//! Calls @p f with the type that holds the values of @p o: integers are read
//! as such, so that nanoseconds since the epoch, or ids, stay exact.
template <typename F>
auto withType(const Opened& o, F&& f)
{
  if(o.wide)
    return f.template operator()<uint64_t>();
  if(o.integral)
    return f.template operator()<int64_t>();
  return f.template operator()<double>();
}

std::optional<Opened>
openDataset(const HighFive::File& f, const QString& qpath, QString& error)
{
  const std::string path = qpath.toStdString();
  std::optional<HighFive::DataSet> ds;
  try
  {
    if(f.getObjectType(path) == HighFive::ObjectType::Dataset)
      ds = f.getDataSet(path);
  }
  catch(const std::exception&)
  {
  }
  if(!ds)
  {
    error = QObject::tr("The file has no dataset %1").arg(qpath);
    return std::nullopt;
  }

  const auto dims = ds->getDimensions();
  if(dims.size() != 1 && dims.size() != 2)
  {
    error = QObject::tr("Dataset %1 has %2 dimensions: only datasets of one or two "
                        "dimensions can be read as a table")
                .arg(qpath)
                .arg(dims.size());
    return std::nullopt;
  }
  const auto type = ds->getDataType();
  if(!isNumeric(type))
  {
    error = QObject::tr("Dataset %1 does not hold numbers").arg(qpath);
    return std::nullopt;
  }

  Opened o{std::move(*ds)};
  o.rows = int64_t(dims[0]);
  o.twoD = dims.size() == 2;
  o.cols = o.twoD ? int64_t(dims[1]) : 1;
  o.integral = type.getClass() == HighFive::DataTypeClass::Integer;
  o.wide = o.integral && type.getSize() >= 8 && H5Tget_sign(type.getId()) == H5T_SGN_NONE;
  if(o.cols == 0 || o.cols > maxPartColumns)
  {
    error = QObject::tr("Dataset %1 has %2 columns").arg(qpath).arg(o.cols);
    return std::nullopt;
  }
  const auto slash = path.find_last_of('/');
  o.name = slash == std::string::npos ? path : path.substr(slash + 1);
  return o;
}

//! Rows [first, first + count) of the dataset, row-major, converted to T by HDF5.
template <typename T>
void readRows(const Opened& o, int64_t first, int64_t count, T* out)
{
  if(o.twoD)
    o.ds.select({std::size_t(first), 0}, {std::size_t(count), std::size_t(o.cols)})
        .read_raw(out);
  else
    o.ds.select({std::size_t(first)}, {std::size_t(count)}).read_raw(out);
}

template <typename T>
std::optional<int64_t> toTime(T v, Dataset::TimeUnit unit) noexcept
{
  if constexpr(std::is_integral_v<T>)
    return Dataset::toNanoseconds(int64_t(v), unit);
  else
    return Dataset::toNanoseconds(double(v), unit);
}

// Integers are read as int64 so that a time column of nanoseconds since the
// epoch stays exact; everything else as double.
template <typename T>
Dataset::TablePtr readTable(
    const Opened& o, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error, HDF5Serial& serial)
{
  const int tc = recipe.timeColumn;
  if(tc >= o.cols)
  {
    error = QObject::tr("No time column %1").arg(tc);
    return {};
  }
  const auto cols = Dataset::detail::selectedColumns(recipe, int(o.cols));
  const int64_t rows = recipe.maxRows >= 0 ? std::min(recipe.maxRows, o.rows) : o.rows;

  Dataset::TableBuilder b{cols.size()};
  for(std::size_t k = 0; k < cols.size(); k++)
    b.setName(k, o.twoD ? "col" + std::to_string(cols[k]) : o.name);
  b.setRate(recipe.rate > 0. ? recipe.rate : 1.);
  b.reserve(rows);

  // Blocks of whole rows, about a million values each: the memory stays
  // bounded and the progress moves.
  const int64_t chunk = std::max<int64_t>(1, (1 << 20) / o.cols);
  std::vector<T> buf;
  buf.resize(std::size_t(std::min(rows, chunk) * o.cols));

  int64_t withoutTime = 0;
  progress.set(0, rows);
  for(int64_t first = 0; first < rows; first += chunk)
  {
    if(progress.cancelled())
    {
      error = QObject::tr("Cancelled");
      return {};
    }
    const int64_t n = std::min(chunk, rows - first);
    serial.yield();
    readRows(o, first, n, buf.data());
    for(int64_t i = 0; i < n; i++)
    {
      const T* row = buf.data() + i * o.cols;
      if(tc >= 0)
      {
        const auto t = toTime(row[tc], recipe.timeUnit);
        if(!t)
        {
          withoutTime++;
          continue;
        }
        b.time(*t);
      }
      for(std::size_t k = 0; k < cols.size(); k++)
        b.number(k, double(row[cols[k]]), o.integral);
      b.endRow();
    }
    progress.set(first + n, rows);
  }

  if(tc >= 0 && b.rows() == 0 && withoutTime > 0)
  {
    error = QObject::tr("No cell of column %1 is a time in the chosen unit").arg(tc);
    return {};
  }
  return b.finalize();
}

Dataset::TablePtr readFile(
    const HighFive::File& f, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error, HDF5Serial& serial)
{
  QString path = recipe.sheetOrDataset;
  if(path.isEmpty())
  {
    const auto all = listDatasets(f, error);
    if(all.empty())
      return {};
    path = all.front();
  }
  auto o = openDataset(f, path, error);
  if(!o)
    return {};
  return o->integral ? readTable<int64_t>(*o, recipe, progress, error, serial)
                     : readTable<double>(*o, recipe, progress, error, serial);
}

std::optional<Dataset::Probe>
probeFile(const QString& file, const Dataset::Recipe* hint, QString& error)
{
  HDF5Serial serial;
  HighFive::SilenceHDF5 silence;
  const HighFive::File f{encodePath(file), HighFive::File::ReadOnly};
  auto parts = listDatasets(f, error);
  if(parts.empty())
    return std::nullopt;

  Dataset::Recipe r;
  r.format = QStringLiteral("hdf5");
  r.sheetOrDataset = parts.front();
  if(hint && std::find(parts.begin(), parts.end(), hint->sheetOrDataset) != parts.end())
    r.sheetOrDataset = hint->sheetOrDataset;
  r.maxRows = 64;

  Dataset::Progress progress;
  auto t = readFile(f, r, progress, error, serial);
  if(!t)
    return std::nullopt;
  auto p = Dataset::detail::probeFromTable(*t, r.format);
  p.suggested.sheetOrDataset = r.sheetOrDataset;
  p.parts = std::move(parts);
  return p;
}

QString describe(const std::exception& e)
{
  return QObject::tr("The HDF5 file could not be read (%1)").arg(QString::fromUtf8(e.what()));
}
}

std::vector<QString> listHDF5Datasets(const QString& file, QString& error)
{
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodePath(file), HighFive::File::ReadOnly};
    return listDatasets(f, error);
  }
  catch(const std::exception& e)
  {
    error = describe(e);
  }
  catch(...)
  {
    error = QObject::tr("The HDF5 file could not be read");
  }
  return {};
}

QString HDF5Reader::format() const noexcept
{
  return QStringLiteral("hdf5");
}

QSet<QString> HDF5Reader::extensions() const noexcept
{
  return {QStringLiteral("h5"), QStringLiteral("hdf5")};
}

std::optional<Dataset::Probe> HDF5Reader::probe(const QString& path, QString& error) const
{
  try
  {
    return probeFile(path, nullptr, error);
  }
  catch(const std::exception& e)
  {
    error = describe(e);
  }
  catch(...)
  {
    error = QObject::tr("The HDF5 file could not be read");
  }
  return std::nullopt;
}

std::optional<Dataset::Probe> HDF5Reader::reprobe(
    const QString& path, const Dataset::Recipe& hint, QString& error) const
{
  try
  {
    return probeFile(path, &hint, error);
  }
  catch(const std::exception& e)
  {
    error = describe(e);
  }
  catch(...)
  {
    error = QObject::tr("The HDF5 file could not be read");
  }
  return std::nullopt;
}

std::optional<int64_t>
HDF5Reader::timeSpan(const QString& path, const Dataset::Recipe& recipe) const
{
  if(recipe.timeColumn < 0)
    return std::nullopt;
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodePath(path), HighFive::File::ReadOnly};
    QString error;
    QString name = recipe.sheetOrDataset;
    if(name.isEmpty())
    {
      const auto all = listDatasets(f, error);
      if(all.empty())
        return std::nullopt;
      name = all.front();
    }
    auto o = openDataset(f, name, error);
    if(!o || recipe.timeColumn >= o->cols)
      return std::nullopt;

    // Every row, by blocks: the rows need not be in time order. They are
    // read whole: past the bound on the cells read, the span is not known.
    constexpr int64_t window = 4096;
    const int64_t rows = recipe.maxRows >= 0 ? std::min(recipe.maxRows, o->rows) : o->rows;
    int64_t cells{};
    if(Dataset::detail::mul_overflow(rows, std::max<int64_t>(1, o->cols), &cells)
       || cells > Dataset::detail::spanScanRows)
      return std::nullopt;
    std::optional<int64_t> lo, hi;
    auto scan = [&]<typename T>(int64_t first, int64_t count, std::vector<T>& buf) {
      buf.resize(std::size_t(count * o->cols));
      readRows(*o, first, count, buf.data());
      for(int64_t i = 0; i < count; i++)
        if(auto t = toTime(buf[i * o->cols + recipe.timeColumn], recipe.timeUnit))
        {
          lo = lo ? std::min(*lo, *t) : *t;
          hi = hi ? std::max(*hi, *t) : *t;
        }
    };
    auto both = [&]<typename T>(std::vector<T>& buf) {
      for(int64_t first = 0; first < rows; first += window)
        scan(first, std::min(window, rows - first), buf);
    };
    withType(*o, [&]<typename T>() {
      std::vector<T> buf;
      both(buf);
    });
    if(!lo)
      return std::nullopt;
    return Dataset::detail::spanBetween(*lo, *hi);
  }
  catch(...)
  {
  }
  return std::nullopt;
}

Dataset::TablePtr HDF5Reader::read(
    const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error) const
{
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodePath(path), HighFive::File::ReadOnly};
    return readFile(f, recipe, progress, error, serial);
  }
  catch(const std::bad_alloc&)
  {
    error = QObject::tr("Not enough memory to read the HDF5 file");
  }
  catch(const std::exception& e)
  {
    error = describe(e);
  }
  catch(...)
  {
    error = QObject::tr("The HDF5 file could not be read");
  }
  return {};
}
}
