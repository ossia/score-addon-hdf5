#include "HDF5Reader.hpp"

#include <Dataset/Readers/Columnar.hpp>
#include <Dataset/Readers/MappedFile.hpp>

#include <DataReader/HDF5Parts.hpp>
#include <DataReader/HDF5ChunkCache.hpp>
#include <DataReader/HDF5Serial.hpp>
#include <DataReader/HDF5Walk.hpp>
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <QFile>
#include <QObject>

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <utility>

namespace DataReader
{
namespace
{
using Dataset::detail::ColumnarTable;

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
void walk(const Node& node, const std::string& prefix, std::vector<HDF5Part>& out,
    HDF5GroupPath& groups)
{
  if(!groups.enter(node.getId()))
    return;
  for(const auto& name : node.listObjectNames())
  {
    const std::string path = prefix + "/" + name;
    try
    {
      switch(node.getObjectType(name))
      {
        case HighFive::ObjectType::Group:
          walk(node.getGroup(name), path, out, groups);
          break;
        case HighFive::ObjectType::Dataset: {
          const auto ds = node.getDataSet(name);
          const auto dims = ds.getDimensions();
          const auto type = ds.getDataType();
          if((dims.size() == 1 || dims.size() == 2) && isNumeric(type))
            out.push_back(makePart(path, dims, type));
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
  groups.leave();
}

//! By path, group by group
std::vector<HDF5Part> listDatasets(const HighFive::File& f, QString& error)
{
  std::vector<HDF5Part> res;
  HDF5GroupPath groups;
  walk(f.getGroup("/"), std::string{}, res, groups);
  if(res.empty())
    error = QObject::tr("The file has no dataset of numbers in one or two dimensions");
  return res;
}

//! The datasets a probe suggests, the first that reads: those of the most
//! values first, by path among as many. Files hold metadata, masks and
//! indices besides their data, often under names that come first (/meta,
//! /quality before /strain). Those of too many columns come last.
std::vector<const HDF5Part*> largestFirst(const std::vector<HDF5Part>& parts)
{
  std::vector<const HDF5Part*> res;
  res.reserve(parts.size());
  for(const auto& p : parts)
    res.push_back(&p);
  std::ranges::stable_sort(res, [](const HDF5Part* a, const HDF5Part* b) {
    if(a->readable() != b->readable())
      return a->readable();
    return a->values() > b->values();
  });
  return res;
}

QString describe(const std::exception& e);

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
  //! Integers of 32 bits or more: past float32, kept exactly too
  bool exact{};
  std::string name;
};

std::optional<Opened>
openDataset(const HighFive::File& f, const QString& qpath, QString& error)
{
  const std::string path = qpath.toStdString();
  std::optional<HighFive::DataSet> ds;
  try
  {
    if(f.getObjectType(path) == HighFive::ObjectType::Dataset)
      ds = openDataSetCached(f, path);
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
  o.exact = o.integral && type.getSize() >= 4;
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
std::optional<int64_t> toTime(T v, Dataset::TimeFormat unit) noexcept
{
  if constexpr(std::is_same_v<T, uint64_t>)
    return v > uint64_t(INT64_MAX) ? std::nullopt
                                   : Dataset::toNanoseconds(int64_t(v), unit);
  else if constexpr(std::is_integral_v<T>)
    return Dataset::toNanoseconds(v, unit);
  else
    return Dataset::toNanoseconds(double(v), unit);
}

//! The bytes of @p rows rows of @p cols columns of @p o and a time once
//! read; the largest int64 when they do not fit one
int64_t tableBytes(const Opened& o, int64_t rows, int64_t cols, bool time) noexcept
{
  // Integers float32 does not hold keep an int64 too (keepExact)
  const int64_t value
      = int64_t(sizeof(float)) + (o.exact ? int64_t(sizeof(int64_t)) : 0);
  const int64_t row = cols * value + (time ? int64_t(sizeof(int64_t)) : 0);
  int64_t bytes{};
  if(rows < 0 || Dataset::detail::mul_overflow(rows, row, &bytes))
    return std::numeric_limits<int64_t>::max();
  return bytes;
}

//! The rows a recipe reads of a dataset.
int64_t rowsRead(const Opened& o, const Dataset::Recipe& recipe) noexcept
{
  return recipe.maxRows >= 0 ? std::min(recipe.maxRows, o.rows) : o.rows;
}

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

//! Rows [begin, end) of the dataset as a table. @p blockOnly: a part of the
//! file being streamed, which may have no row with a time.
template <typename T>
Dataset::TablePtr readTable(
    const Opened& o, const Dataset::Recipe& recipe, int64_t begin, int64_t end,
    Dataset::Progress& progress, QString& error, HDF5Serial& serial,
    bool blockOnly = false)
{
  const int tc = recipe.timeColumn;
  if(tc >= o.cols)
  {
    error = QObject::tr("No time column %1").arg(tc);
    return {};
  }
  const auto cols = Dataset::detail::selectedColumns(recipe, int(o.cols));
  const int64_t rows = end - begin;
  // The rows the file says it has, before anything is reserved for them
  if(const int64_t bytes = tableBytes(o, rows, int64_t(cols.size()), tc >= 0);
     bytes > Dataset::detail::tableLimit())
  {
    error = QObject::tr(
                "%1 says it holds %2 rows, %3 bytes once read, past the memory budget "
                "of %4 bytes (Settings > Data)")
                .arg(QString::fromStdString(o.name))
                .arg(rows)
                .arg(bytes)
                .arg(Dataset::detail::tableLimit());
    return {};
  }

  ColumnarTable table;
  for(int c : cols)
  {
    Dataset::detail::ColumnPlan plan;
    plan.kind = Dataset::detail::ColumnPlan::Number;
    plan.integral = o.integral;
    plan.name = o.twoD ? "col" + std::to_string(c) : o.name;
    table.addColumn(plan, plan.name, {});
  }
  table.setTimeColumn(tc >= 0);
  table.setOrder(recipe.order);
  table.reserve(rows);

  // Blocks of whole rows, about a million values each: the memory stays
  // bounded and the progress moves.
  const int64_t chunk = std::max<int64_t>(1, (1 << 20) / o.cols);
  std::vector<T> buf;
  buf.resize(std::size_t(std::min(rows, chunk) * o.cols));

  int64_t withoutTime = 0;
  if(!blockOnly)
    progress.set(0, rows);
  for(int64_t first = begin; first < end; first += chunk)
  {
    if(progress.cancelled())
    {
      error = QObject::tr("Cancelled");
      return {};
    }
    const int64_t n = std::min(chunk, end - first);
    serial.yield();
    readRows(o, first, n, buf.data());
    if(tc >= 0)
    {
      for(int64_t i = 0; i < n; i++)
      {
        const auto t = toTime(buf[i * o.cols + tc], Dataset::TimeFormat::of(recipe));
        table.time().push_back(t.value_or(0));
        table.timeMissing().push_back(!t);
        withoutTime += !t;
      }
    }
    for(std::size_t k = 0; k < cols.size(); k++)
    {
      auto& col = table.column(k);
      const T* cells = buf.data() + cols[k];
      const std::size_t base = col.flat.size();
      for(int64_t i = 0; i < n; i++)
      {
        const T v = cells[i * o.cols];
        if constexpr(std::is_integral_v<T>)
          if(!std::in_range<int32_t>(v))
            col.wide = true;
        col.flat.push_back(float(v));
      }
      // Kept where float32 does not hold them; past int64, none are
      if constexpr(std::is_integral_v<T>)
        ColumnarTable::keepExact(col, base, n, [&](int64_t i) {
          const T v = cells[i * o.cols];
          return std::in_range<int64_t>(v) ? int64_t(v) : Dataset::missingInteger;
        });
    }
    table.endBatch(n);
    // Past the memory budget: finish() says so
    if(table.overBudget())
      break;
    if(!blockOnly)
      progress.set(first + n - begin, rows);
  }

  if(tc >= 0 && withoutTime == rows && rows > 0)
  {
    // A block without a row that has a time: no rows, not an error
    if(blockOnly)
      return std::make_shared<Dataset::Table>();
    error = QObject::tr("No cell of column %1 is a time in the chosen unit").arg(tc);
    return {};
  }
  return table.finish(recipe.rate > 0. ? recipe.rate : 1., error);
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
    path = all.front().path;
  }
  auto o = openDataset(f, path, error);
  if(!o)
    return {};
  const int64_t rows = rowsRead(*o, recipe);
  return withType(*o, [&]<typename T>() {
    return readTable<T>(*o, recipe, 0, rows, progress, error, serial);
  });
}

//! The dataset of @p recipe in @p f: its path, or the first one.
std::optional<Opened>
openRecipe(const HighFive::File& f, const Dataset::Recipe& recipe, QString& error)
{
  QString path = recipe.sheetOrDataset;
  if(path.isEmpty())
  {
    const auto all = listDatasets(f, error);
    if(all.empty())
      return std::nullopt;
    path = all.front().path;
  }
  return openDataset(f, path, error);
}

/**
 * @brief A streamed dataset: blocks of rows read as hyperslabs.
 *
 * The file stays open. Its HDF5 objects are created, used and destroyed
 * under an HDF5Serial.
 */
class HDF5RowSource final : public Dataset::BlockRowSource
{
public:
  std::optional<HighFive::File> file;
  std::optional<Opened> dataset;
  Dataset::Recipe recipe;
  int64_t rows{};
  int64_t blockRows{1};

  ~HDF5RowSource() override
  {
    HDF5Serial serial;
    dataset.reset();
    file.reset();
  }

protected:
  Dataset::TablePtr decodeBlock(int64_t b, QString& error) const override
  {
    try
    {
      HDF5Serial serial;
      HighFive::SilenceHDF5 silence;
      const int64_t begin = b * blockRows;
      const int64_t end = std::min(rows, begin + blockRows);
      Dataset::Progress progress;
      return withType(*dataset, [&]<typename T>() {
        return readTable<T>(*dataset, recipe, begin, end, progress, error, serial, true);
      });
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
};

std::optional<Dataset::Probe>
probeFile(const QString& file, const Dataset::Recipe* hint, QString& error)
{
  HDF5Serial serial;
  HighFive::SilenceHDF5 silence;
  const HighFive::File f{encodePath(file), HighFive::File::ReadOnly};
  const auto parts = listDatasets(f, error);
  if(parts.empty())
    return std::nullopt;

  Dataset::Recipe r;
  r.format = QStringLiteral("hdf5");
  r.maxRows = 64;

  Dataset::Progress progress;
  Dataset::TablePtr t;
  if(hint && std::ranges::any_of(parts, [&](const HDF5Part& p) {
       return p.path == hint->sheetOrDataset;
     }))
  {
    r.sheetOrDataset = hint->sheetOrDataset;
    t = readFile(f, r, progress, error, serial);
  }
  else
  {
    // One that does not read, of a filter this HDF5 has not for instance, does
    // not keep the others from being chosen. The error is that of the largest.
    t = firstThatReads(largestFirst(parts), error, [&](const HDF5Part& p, QString& e) {
      r.sheetOrDataset = p.path;
      return readFile(f, r, progress, e, serial);
    });
  }
  if(!t)
    return std::nullopt;
  auto p = Dataset::detail::probeFromTable(*t, r.format);
  p.suggested.sheetOrDataset = r.sheetOrDataset;
  namesAndDetails(parts, p.parts, p.partDetails);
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
    std::vector<QString> names;
    for(auto& p : listDatasets(f, error))
      names.push_back(std::move(p.path));
    return names;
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
      name = all.front().path;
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
        if(auto t = toTime(
               buf[i * o->cols + recipe.timeColumn], Dataset::TimeFormat::of(recipe)))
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

int64_t
HDF5Reader::memoryEstimate(const QString& path, const Dataset::Recipe& recipe) const
{
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodePath(path), HighFive::File::ReadOnly};
    QString error;
    auto o = openRecipe(f, recipe, error);
    if(!o)
      return 0;
    const auto cols = Dataset::detail::selectedColumns(recipe, int(o->cols));
    return tableBytes(
        *o, rowsRead(*o, recipe), int64_t(cols.size()), recipe.timeColumn >= 0);
  }
  catch(...)
  {
  }
  return 0;
}

Dataset::StreamPtr HDF5Reader::openStream(
    const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error) const
{
  try
  {
    auto src = std::make_shared<HDF5RowSource>();
    {
      HDF5Serial serial;
      HighFive::SilenceHDF5 silence;
      src->file.emplace(encodePath(path), HighFive::File::ReadOnly);
      src->dataset = openRecipe(*src->file, recipe, error);
      if(!src->dataset)
        return {};
      if(recipe.timeColumn >= src->dataset->cols)
      {
        error = QObject::tr("No time column %1").arg(recipe.timeColumn);
        return {};
      }
    }
    src->recipe = recipe;
    src->rows = rowsRead(*src->dataset, recipe);
    src->blockRows
        = blockRows > 0 ? blockRows : std::max<int64_t>(64, (1 << 16) / src->dataset->cols);
    const int64_t blocks = (src->rows + src->blockRows - 1) / src->blockRows;
    const int64_t rows = src->rows;
    // The blocks stop at the rows of the recipe: no limit within one
    auto s = Dataset::BlockRowSource::index(
        std::move(src), blocks, -1, rows, recipe.order, progress, error);
    if(s && s->schema.rows == 0 && rows > 0 && recipe.timeColumn >= 0)
    {
      error = QObject::tr("No cell of column %1 is a time in the chosen unit")
                  .arg(recipe.timeColumn);
      return {};
    }
    return s;
  }
  catch(const std::bad_alloc&)
  {
    error = QObject::tr("Not enough memory to index the HDF5 file");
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
