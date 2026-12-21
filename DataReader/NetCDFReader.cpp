#include "NetCDFReader.hpp"

#include <Dataset/Readers/MappedFile.hpp>
#include <Dataset/Readers/Columnar.hpp>

#include <ossia/math/safe_math.hpp>

#include <DataReader/HDF5Parts.hpp>
#include <DataReader/HDF5ChunkCache.hpp>
#include <DataReader/HDF5Serial.hpp>
#include <DataReader/HDF5Walk.hpp>
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <QDebug>
#include <QFile>
#include <QObject>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <span>

namespace DataReader
{
namespace
{
using Dataset::detail::ColumnarTable;
using Dataset::detail::ColumnPlan;
using Dataset::detail::NativeTime;

std::string encodeNetCDFPath(const QString& path)
{
  return QFile::encodeName(path).toStdString();
}

/// Attributes, through the C API: HighFive reads neither the variable-length
/// references of DIMENSION_LIST nor attributes of any type as numbers.
struct H5Handle
{
  hid_t id{-1};
  herr_t (*close)(hid_t){};
  H5Handle(hid_t i, herr_t (*c)(hid_t)) noexcept
      : id{i}
      , close{c}
  {
  }
  H5Handle(const H5Handle&) = delete;
  H5Handle& operator=(const H5Handle&) = delete;
  ~H5Handle()
  {
    if(id >= 0)
      close(id);
  }
  explicit operator bool() const noexcept { return id >= 0; }
};

std::optional<std::string> stringAttribute(hid_t obj, const char* name)
{
  if(H5Aexists(obj, name) <= 0)
    return std::nullopt;
  H5Handle a{H5Aopen(obj, name, H5P_DEFAULT), H5Aclose};
  if(!a)
    return std::nullopt;
  H5Handle t{H5Aget_type(a.id), H5Tclose};
  H5Handle sp{H5Aget_space(a.id), H5Sclose};
  if(!t || !sp || H5Tget_class(t.id) != H5T_STRING
     || H5Sget_simple_extent_npoints(sp.id) != 1)
    return std::nullopt;
  // HDF5 converts no text between ASCII (netCDF-C) and UTF-8 (h5py,
  // h5netcdf, xarray): read it in the character set it was written in
  const H5T_cset_t cset = H5Tget_cset(t.id);
  if(cset != H5T_CSET_ASCII && cset != H5T_CSET_UTF8)
    return std::nullopt;

  if(H5Tis_variable_str(t.id) > 0)
  {
    H5Handle mt{H5Tcopy(H5T_C_S1), H5Tclose};
    if(!mt || H5Tset_size(mt.id, H5T_VARIABLE) < 0 || H5Tset_cset(mt.id, cset) < 0)
      return std::nullopt;
    char* s{};
    if(H5Aread(a.id, mt.id, &s) < 0)
      return std::nullopt;
    std::string res = s ? s : "";
    if(s)
      H5free_memory(s);
    return res;
  }

  const std::size_t size = H5Tget_size(t.id);
  if(size == 0 || size > (1u << 20))
    return std::nullopt;
  H5Handle mt{H5Tcopy(H5T_C_S1), H5Tclose};
  if(!mt || H5Tset_size(mt.id, size) < 0 || H5Tset_cset(mt.id, cset) < 0)
    return std::nullopt;
  std::string buf(size, '\0');
  if(H5Aread(a.id, mt.id, buf.data()) < 0)
    return std::nullopt;
  buf.resize(std::strlen(buf.c_str()));
  return buf;
}

//! The values of a numeric attribute, converted to double by HDF5.
std::vector<double> numberAttribute(hid_t obj, const char* name)
{
  if(H5Aexists(obj, name) <= 0)
    return {};
  H5Handle a{H5Aopen(obj, name, H5P_DEFAULT), H5Aclose};
  if(!a)
    return {};
  H5Handle t{H5Aget_type(a.id), H5Tclose};
  H5Handle sp{H5Aget_space(a.id), H5Sclose};
  if(!t || !sp)
    return {};
  const auto c = H5Tget_class(t.id);
  const auto n = H5Sget_simple_extent_npoints(sp.id);
  if((c != H5T_INTEGER && c != H5T_FLOAT) || n < 1 || n > 64)
    return {};
  std::vector<double> v(static_cast<std::size_t>(n));
  if(H5Aread(a.id, H5T_NATIVE_DOUBLE, v.data()) < 0)
    return {};
  return v;
}

bool isDimensionScale(hid_t ds)
{
  auto c = stringAttribute(ds, "CLASS");
  return c && *c == "DIMENSION_SCALE";
}

//! A dimension without a coordinate variable is a scale of no data
bool isPureDimension(hid_t ds)
{
  auto n = stringAttribute(ds, "NAME");
  return n && n->starts_with("This is a netCDF dimension but not a netCDF variable");
}

//! The path of the dimension scale attached to dimension @p dim, empty if none
std::string dimensionScale(hid_t ds, int dim, int ndims)
{
  if(H5Aexists(ds, "DIMENSION_LIST") <= 0)
    return {};
  H5Handle a{H5Aopen(ds, "DIMENSION_LIST", H5P_DEFAULT), H5Aclose};
  if(!a)
    return {};
  H5Handle sp{H5Aget_space(a.id), H5Sclose};
  H5Handle ft{H5Aget_type(a.id), H5Tclose};
  if(!sp || !ft || H5Sget_simple_extent_npoints(sp.id) != ndims
     || H5Tget_class(ft.id) != H5T_VLEN)
    return {};
  H5Handle base{H5Tget_super(ft.id), H5Tclose};
  if(!base || H5Tequal(base.id, H5T_STD_REF_OBJ) <= 0)
    return {};

  H5Handle mt{H5Tvlen_create(H5T_STD_REF_OBJ), H5Tclose};
  if(!mt)
    return {};
  std::vector<hvl_t> v(static_cast<std::size_t>(ndims));
  if(H5Aread(a.id, mt.id, v.data()) < 0)
    return {};

  std::string res;
  if(v[dim].len >= 1 && v[dim].p)
  {
    hobj_ref_t ref{};
    std::memcpy(&ref, v[dim].p, sizeof(ref));
    char name[1024]{};
    const ssize_t len = H5Rget_name(ds, H5R_OBJECT, &ref, name, sizeof(name));
    if(len > 0 && std::size_t(len) < sizeof(name))
      res.assign(name, std::size_t(len));
  }
#if H5_VERSION_GE(1, 12, 0)
  H5Treclaim(mt.id, sp.id, H5P_DEFAULT, v.data());
#else
  H5Dvlen_reclaim(mt.id, sp.id, H5P_DEFAULT, v.data());
#endif
  return res;
}

bool isNetCDFNumeric(const HighFive::DataType& t)
{
  const auto c = t.getClass();
  return c == HighFive::DataTypeClass::Integer || c == HighFive::DataTypeClass::Float;
}

/// CF conventions ///
struct CFAttributes
{
  double scale{1.};
  double offset{0.};
  bool packed{};
  //! Raw values meaning "missing"
  std::vector<double> missing;
  std::optional<double> validMin, validMax;
  std::string units;
  std::string calendar;
  //! `_Unsigned` data in a signed type, or the other way: 2^bits to add to
  //! the negative values, or to take off those past the largest signed one
  double addToNegative{};
  double takeOffLarge{};

  template <typename T>
  T stored(T v) const noexcept
  {
    if(addToNegative > 0. && v < 0)
      return v + T(addToNegative);
    if(takeOffLarge > 0. && v >= T(takeOffLarge / 2.))
      return v - T(takeOffLarge);
    return v;
  }
  template <typename T>
  void stored(T* v, std::size_t n) const noexcept
  {
    if(addToNegative > 0. || takeOffLarge > 0.)
      for(std::size_t i = 0; i < n; i++)
        v[i] = stored(v[i]);
  }

  bool isMissing(double raw) const noexcept
  {
    if(ossia::safe_isnan(raw))
      return true;
    for(double m : missing)
      if(raw == m)
        return true;
    return (validMin && raw < *validMin) || (validMax && raw > *validMax);
  }
  double unpack(double raw) const noexcept { return raw * scale + offset; }
};

//! netCDF's default fill values (netcdf.h, NC_FILL_*), by HDF5 type
std::optional<double> defaultFill(hid_t type)
{
  const auto c = H5Tget_class(type);
  const auto size = H5Tget_size(type);
  if(c == H5T_FLOAT)
    return size == 4 ? double(9.9692099683868690e+36f) : 9.9692099683868690e+36;
  if(c != H5T_INTEGER)
    return std::nullopt;
  const bool sign = H5Tget_sign(type) == H5T_SGN_2;
  switch(size)
  {
    case 1:
      // netCDF does not mask the bytes by default
      return std::nullopt;
    case 2:
      return sign ? -32767. : 65535.;
    case 4:
      return sign ? -2147483647. : 4294967295.;
    case 8:
      return sign ? -9223372036854775806. : 18446744073709551614.;
    default:
      return std::nullopt;
  }
}

CFAttributes readCF(const HighFive::DataSet& ds)
{
  CFAttributes cf;
  const hid_t id = ds.getId();
  const H5Handle type{H5Dget_type(id), H5Tclose};
  if(!type)
    return cf;
  const bool integer = H5Tget_class(type.id) == H5T_INTEGER;
  const auto size = H5Tget_size(type.id);
  if(integer)
  {
    if(auto u = stringAttribute(id, "_Unsigned"))
    {
      const auto text = QString::fromStdString(*u).trimmed();
      const bool sign = H5Tget_sign(type.id) == H5T_SGN_2;
      const double modulus = std::ldexp(1., int(size * 8));
      if(sign && text.compare(u"true", Qt::CaseInsensitive) == 0)
        cf.addToNegative = modulus;
      else if(!sign && text.compare(u"false", Qt::CaseInsensitive) == 0)
        cf.takeOffLarge = modulus;
    }
  }
  // The values of an attribute that are compared to the data, as the data has
  // them: 1e20 written as a double is another number in float32
  const auto asData = [&](double v) {
    if(integer)
      return cf.stored(v);
    if(size == 4 && std::abs(v) <= double(std::numeric_limits<float>::max()))
      return double(float(v));
    return v;
  };
  if(auto v = numberAttribute(id, "scale_factor"); !v.empty())
  {
    cf.scale = v[0];
    cf.packed = true;
  }
  if(auto v = numberAttribute(id, "add_offset"); !v.empty())
  {
    cf.offset = v[0];
    cf.packed = true;
  }
  if(auto v = numberAttribute(id, "_FillValue"); !v.empty())
    cf.missing.push_back(asData(v[0]));
  else if(auto f = defaultFill(type.id))
    cf.missing.push_back(asData(*f));
  for(double m : numberAttribute(id, "missing_value"))
    cf.missing.push_back(asData(m));
  if(auto v = numberAttribute(id, "valid_range"); v.size() == 2)
  {
    const double a = asData(v[0]), b = asData(v[1]);
    cf.validMin = std::min(a, b);
    cf.validMax = std::max(a, b);
  }
  else
  {
    if(auto lo = numberAttribute(id, "valid_min"); !lo.empty())
      cf.validMin = asData(lo[0]);
    if(auto hi = numberAttribute(id, "valid_max"); !hi.empty())
      cf.validMax = asData(hi[0]);
  }
  cf.units = stringAttribute(id, "units").value_or("");
  cf.calendar = stringAttribute(id, "calendar").value_or("");
  return cf;
}

/// Walk ///
template <typename Node>
void walkNetCDF(
    const Node& node, const std::string& prefix, std::vector<HDF5Part>& out,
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
          walkNetCDF(node.getGroup(name), path, out, groups);
          break;
        case HighFive::ObjectType::Dataset: {
          const auto ds = node.getDataSet(name);
          const auto dims = ds.getDimensions();
          const auto type = ds.getDataType();
          if((dims.size() == 1 || dims.size() == 2) && isNetCDFNumeric(type)
             && !isDimensionScale(ds.getId()))
            out.push_back(makePart(path, dims, type));
          break;
        }
        default:
          break;
      }
    }
    catch(const std::exception&)
    {
      // A dangling or external link: not a variable of this file
    }
  }
  groups.leave();
}

std::vector<HDF5Part> listVariables(const HighFive::File& f, QString& error)
{
  std::vector<HDF5Part> res;
  HDF5GroupPath groups;
  walkNetCDF(f.getGroup("/"), std::string{}, res, groups);
  if(res.empty())
    error = QObject::tr(
        "The file has no variable of numbers in one or two dimensions");
  return res;
}

//! A variable that reads as a table, with its coordinate along its first
//! dimension.
struct Variable
{
  HighFive::DataSet ds;
  std::string name;
  int64_t rows{};
  int64_t cols{1};
  bool twoD{};
  bool integral{};
  //! Integers that an int64 holds: all but unsigned 64-bit ones
  bool int64Holds{};
  //! Integers of 32 bits or more, of the values and of the coordinate:
  //! past float32, kept exactly too when not packed
  bool bigIntegers{};
  bool coordBigIntegers{};
  CFAttributes cf;

  std::optional<HighFive::DataSet> coord;
  std::string coordName;
  bool coordIntegral{};
  //! May be less than `rows`: the rows after have no coordinate
  int64_t coordRows{};
  CFAttributes coordCf;
  std::optional<CFTimeUnit> time;

  int coordColumns() const noexcept { return coord ? 1 : 0; }
  int fileColumns() const noexcept { return coordColumns() + int(cols); }
};

std::string lastComponent(const std::string& path)
{
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::optional<Variable>
openVariable(const HighFive::File& f, const QString& qpath, QString& error)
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
    error = QObject::tr("The file has no variable %1").arg(qpath);
    return std::nullopt;
  }

  const auto dims = ds->getDimensions();
  if(dims.size() != 1 && dims.size() != 2)
  {
    error = QObject::tr("Variable %1 has %2 dimensions: only variables of one or two "
                        "dimensions can be read as a table")
                .arg(qpath)
                .arg(dims.size());
    return std::nullopt;
  }
  const auto type = ds->getDataType();
  if(!isNetCDFNumeric(type))
  {
    error = QObject::tr("Variable %1 does not hold numbers").arg(qpath);
    return std::nullopt;
  }

  Variable v{std::move(*ds)};
  v.name = lastComponent(path);
  v.rows = int64_t(dims[0]);
  v.twoD = dims.size() == 2;
  v.cols = v.twoD ? int64_t(dims[1]) : 1;
  v.integral = type.getClass() == HighFive::DataTypeClass::Integer;
  v.int64Holds = v.integral
                 && (type.getSize() < 8 || H5Tget_sign(type.getId()) != H5T_SGN_NONE);
  v.bigIntegers = v.integral && type.getSize() >= 4;
  if(v.cols == 0 || v.cols > maxPartColumns)
  {
    error = QObject::tr("Variable %1 has %2 columns").arg(qpath).arg(v.cols);
    return std::nullopt;
  }
  v.cf = readCF(v.ds);
  // Signed 64-bit data that is unsigned: as an unsigned type
  if(type.getSize() >= 8 && v.cf.addToNegative > 0.)
    v.int64Holds = false;

  // The coordinate variable of the first dimension
  const auto scale = dimensionScale(v.ds.getId(), 0, int(dims.size()));
  if(!scale.empty() && scale != path)
  {
    try
    {
      if(f.getObjectType(scale) == HighFive::ObjectType::Dataset)
      {
        auto c = openDataSetCached(f, scale);
        const auto cdims = c.getDimensions();
        // Of another length when the writer of an unlimited dimension stopped
        // between the two
        if(cdims.size() == 1 && cdims[0] > 0
           && isNetCDFNumeric(c.getDataType()) && !isPureDimension(c.getId()))
        {
          v.coordName = lastComponent(scale);
          v.coordIntegral = c.getDataType().getClass() == HighFive::DataTypeClass::Integer;
          v.coordBigIntegers = v.coordIntegral && c.getDataType().getSize() >= 4;
          v.coordCf = readCF(c);
          v.coordRows = int64_t(cdims[0]);
          v.time = parseCFTimeUnit(v.coordCf.units, v.coordCf.calendar);
          if(!v.time && v.coordCf.units.find(" since ") != std::string::npos)
            qWarning() << "NetCDF:" << QString::fromStdString(v.coordName)
                       << "is in the calendar"
                       << QString::fromStdString(v.coordCf.calendar)
                       << "which is not supported: it is read as numbers";
          v.coord = std::move(c);
        }
      }
    }
    catch(const std::exception&)
    {
    }
  }
  return v;
}

/// Values ///
constexpr int64_t nsPerCFDay = 86'400'000'000'000;

//! Whole days and the rest apart: the time since the epoch, or the epoch, may
//! not fit in nanoseconds when the date they make does.
std::optional<int64_t> cfTime(const CFTimeUnit& u, double raw, int64_t iraw, bool integral) noexcept
{
  // Every unit divides the day
  const int64_t perDay = nsPerCFDay / u.unitNs;
  int64_t days{}, ns{};
  if(integral)
  {
    days = iraw / perDay;
    ns = (iraw - days * perDay) * u.unitNs;
  }
  else
  {
    const double whole = std::floor(raw / double(perDay));
    if(!ossia::safe_isfinite(raw) || std::abs(whole) > 1e15)
      return std::nullopt;
    days = int64_t(whole);
    ns = std::llround((raw - whole * double(perDay)) * double(u.unitNs));
  }
  int64_t res{};
  if(Dataset::detail::add_overflow(days, u.epochDays, &days)
     || Dataset::detail::mul_overflow(days, nsPerCFDay, &res)
     || Dataset::detail::add_overflow(res, ns, &res)
     || Dataset::detail::add_overflow(res, u.epochNs, &res))
    return std::nullopt;
  return res;
}

//! Rows [first, first + count) of a dataset, converted to T by HDF5.
template <typename T>
void readRows(
    const HighFive::DataSet& ds, bool twoD, int64_t cols, int64_t first, int64_t count,
    T* out)
{
  if(twoD)
    ds.select({std::size_t(first), 0}, {std::size_t(count), std::size_t(cols)})
        .read_raw(out);
  else
    ds.select({std::size_t(first)}, {std::size_t(count)}).read_raw(out);
}

//! Rows [first, first + n) of the variable, as its attributes say to take them.
template <typename T>
void readValues(const Variable& v, int64_t first, int64_t n, T* out)
{
  readRows(v.ds, v.twoD, v.cols, first, n, out);
  v.cf.stored(out, std::size_t(n * v.cols));
}

//! A data column of integers taken as the time, for rows [first, first + n):
//! read as integers, exact past 2^53, as the coordinate is.
bool exactTimeColumn(const Variable& v, int tc) noexcept
{
  return tc >= v.coordColumns() && v.integral && !v.cf.packed;
}
void readTimeColumn(const Variable& v, int tc, int64_t first, int64_t n, std::vector<int64_t>& out)
{
  out.resize(std::size_t(n));
  const auto col = std::size_t(tc - v.coordColumns());
  if(v.twoD)
    v.ds.select({std::size_t(first), col}, {std::size_t(n), 1}).read_raw(out.data());
  else
    v.ds.select({std::size_t(first)}, {std::size_t(n)}).read_raw(out.data());
  if(v.int64Holds)
    v.cf.stored(out.data(), out.size());
}

//! The coordinate of rows [first, first + count): raw doubles, and exact
//! integers when it holds integers.
struct CoordBlock
{
  std::vector<double> raw;
  std::vector<int64_t> iraw;
  void read(const Variable& v, int64_t first, int64_t n)
  {
    // Past its end, no coordinate
    const int64_t there = std::clamp<int64_t>(v.coordRows - first, 0, n);
    raw.assign(std::size_t(n), std::numeric_limits<double>::quiet_NaN());
    if(v.coordIntegral)
      iraw.assign(std::size_t(n), 0);
    if(there == 0)
      return;
    readRows(*v.coord, false, 1, first, there, raw.data());
    v.coordCf.stored(raw.data(), std::size_t(there));
    if(v.coordIntegral)
    {
      readRows(*v.coord, false, 1, first, there, iraw.data());
      if(v.coord->getDataType().getSize() < 8)
        v.coordCf.stored(iraw.data(), std::size_t(there));
    }
  }
  std::optional<int64_t> time(const Variable& v, int64_t i, Dataset::TimeFormat unit) const
  {
    const double r = raw[i];
    if(v.coordCf.isMissing(r))
      return std::nullopt;
    if(v.time)
    {
      const bool exact = v.coordIntegral && !v.coordCf.packed;
      return cfTime(*v.time, v.coordCf.unpack(r), exact ? iraw[i] : 0, exact);
    }
    if(v.coordIntegral && !v.coordCf.packed)
      return Dataset::toNanoseconds(iraw[i], unit);
    return Dataset::toNanoseconds(v.coordCf.unpack(r), unit);
  }
};

ColumnPlan coordinatePlan(const Variable& v)
{
  ColumnPlan p;
  p.name = v.coordName;
  if(v.time)
  {
    p.kind = ColumnPlan::Time;
    p.time = NativeTime::Date;
    p.nsPerUnit = 1;
  }
  else
  {
    p.kind = ColumnPlan::Number;
    p.integral = v.coordIntegral && !v.coordCf.packed;
    p.unit = v.coordCf.units;
  }
  return p;
}

ColumnPlan variablePlan(const Variable& v, int64_t c)
{
  ColumnPlan p;
  p.kind = ColumnPlan::Number;
  p.integral = v.integral && !v.cf.packed;
  p.name = v.twoD ? v.name + "_" + std::to_string(c) : v.name;
  p.unit = v.cf.units;
  return p;
}

std::vector<ColumnPlan> plansOf(const Variable& v)
{
  std::vector<ColumnPlan> plans;
  plans.reserve(std::size_t(v.fileColumns()));
  if(v.coord)
    plans.push_back(coordinatePlan(v));
  for(int64_t c = 0; c < v.cols; c++)
    plans.push_back(variablePlan(v, c));
  return plans;
}

void pushNumber(ColumnarTable::Column& col, double x, bool missing)
{
  if(missing)
  {
    Dataset::detail::setMissing(col.flat.emplace_back());
    return;
  }
  if(col.plan.integral && (x > std::numeric_limits<int32_t>::max()
                           || x < std::numeric_limits<int32_t>::min()))
    col.wide = true;
  col.flat.push_back(float(x));
}

//! The rows a recipe reads of a variable.
int64_t rowsRead(const Variable& v, const Dataset::Recipe& recipe) noexcept
{
  return recipe.maxRows >= 0 ? std::min(recipe.maxRows, v.rows) : v.rows;
}

//! The bytes of @p rows rows of the columns @p cols of @p v and a time once
//! read; the largest int64 when they do not fit one
int64_t variableBytes(
    const Variable& v, std::span<const int> cols, bool time, int64_t rows) noexcept
{
  // A coordinate of dates is text: a value per row, and its text. Integers
  // float32 does not hold keep an int64 too (keepExact).
  constexpr int64_t dateText = 32;
  const int64_t exact = int64_t(sizeof(int64_t));
  int64_t row = time ? int64_t(sizeof(int64_t)) : 0;
  for(int c : cols)
  {
    if(c < v.coordColumns())
      row += v.time ? int64_t(sizeof(ossia::value)) + dateText
                    : int64_t(sizeof(float))
                          + (v.coordBigIntegers && !v.coordCf.packed ? exact : 0);
    else
      row += int64_t(sizeof(float))
             + (v.bigIntegers && v.int64Holds && !v.cf.packed ? exact : 0);
  }
  int64_t bytes{};
  if(rows < 0 || Dataset::detail::mul_overflow(rows, row, &bytes))
    return std::numeric_limits<int64_t>::max();
  return bytes;
}

//! Rows [begin, end) of the variable as a table. @p blockOnly: a part of the
//! file being streamed, without progress.
Dataset::TablePtr readVariable(
    const Variable& v, const Dataset::Recipe& recipe, int64_t begin, int64_t end,
    Dataset::Progress& progress, QString& error, HDF5Serial& serial,
    bool blockOnly = false)
{
  const int ncols = v.fileColumns();
  const int tc = recipe.timeColumn;
  if(tc >= ncols)
  {
    error = QObject::tr("No time column %1").arg(tc);
    return {};
  }
  const auto plans = plansOf(v);
  const auto cols = Dataset::detail::selectedColumns(recipe, ncols);
  const int coordCols = v.coordColumns();

  ColumnarTable table;
  for(int c : cols)
    table.addColumn(plans[c], plans[c].name, plans[c].unit);
  table.setTimeColumn(tc >= 0);
  const int64_t rows = end - begin;
  // The rows the file says it has, before anything is reserved for them
  if(const int64_t bytes = variableBytes(v, cols, tc >= 0, rows);
     bytes > Dataset::detail::tableLimit())
  {
    error = QObject::tr(
                "%1 says it holds %2 rows, %3 bytes once read, past the memory budget "
                "of %4 bytes (Settings > Data)")
                .arg(QString::fromStdString(v.name))
                .arg(rows)
                .arg(bytes)
                .arg(Dataset::detail::tableLimit());
    return {};
  }
  table.reserve(rows);

  const bool needCoord
      = v.coord
        && (tc == 0 || std::find(cols.begin(), cols.end(), 0) != cols.end());
  const int64_t chunk = std::max<int64_t>(1, (1 << 20) / v.cols);
  std::vector<double> buf;
  buf.resize(std::size_t(std::min(rows, chunk) * v.cols));
  CoordBlock coord;
  const bool exactTime = exactTimeColumn(v, tc);
  std::vector<int64_t> itime;
  // Integers, not packed: read as integers, then kept exactly where float32
  // does not hold them (ColumnarTable::keepExact)
  const bool exactValues = v.int64Holds && !v.cf.packed;
  const bool exactCoord = v.coord && !v.time && v.coordIntegral && !v.coordCf.packed;
  std::vector<int64_t> ibuf;
  if(exactValues)
    ibuf.resize(buf.size());
  std::vector<std::size_t> base(cols.size());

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
    if(exactValues)
    {
      readValues(v, first, n, ibuf.data());
      std::transform(
          ibuf.begin(), ibuf.begin() + n * v.cols, buf.begin(),
          [](int64_t x) { return double(x); });
    }
    else
      readValues(v, first, n, buf.data());
    for(std::size_t k = 0; k < cols.size(); k++)
      base[k] = table.column(k).flat.size();
    if(needCoord)
      coord.read(v, first, n);
    if(exactTime)
      readTimeColumn(v, tc, first, n, itime);

    for(int64_t i = 0; i < n; i++)
    {
      const double* row = buf.data() + i * v.cols;
      if(tc >= 0)
      {
        std::optional<int64_t> t;
        if(tc < coordCols)
          t = coord.time(v, i, Dataset::TimeFormat::of(recipe));
        else if(const double raw = row[tc - coordCols]; !v.cf.isMissing(raw))
          t = exactTime
                  ? Dataset::toNanoseconds(itime[i], Dataset::TimeFormat::of(recipe))
                  : Dataset::toNanoseconds(v.cf.unpack(raw), Dataset::TimeFormat::of(recipe));
        table.time().push_back(t.value_or(0));
        table.timeMissing().push_back(!t);
      }
      for(std::size_t k = 0; k < cols.size(); k++)
      {
        auto& col = table.column(k);
        const int c = cols[k];
        if(c < coordCols)
        {
          const double r = coord.raw[i];
          const bool missing = v.coordCf.isMissing(r);
          if(v.time)
          {
            auto ns = missing ? std::nullopt
                              : coord.time(v, i, Dataset::TimeFormat::of(recipe));
            auto text = ns ? Dataset::detail::formatIso8601(*ns) : std::string{};
            col.gen.emplace_back(
                !text.empty() && col.charge(int64_t(text.size()))
                    ? ossia::value{std::move(text)}
                    : ossia::value{});
          }
          else
            pushNumber(col, v.coordCf.unpack(r), missing);
        }
        else
        {
          const double raw = row[c - coordCols];
          pushNumber(col, v.cf.unpack(raw), v.cf.isMissing(raw));
        }
      }
    }
    for(std::size_t k = 0; k < cols.size(); k++)
    {
      const int c = cols[k];
      if(c < coordCols ? exactCoord : exactValues)
        ColumnarTable::keepExact(table.column(k), base[k], n, [&](int64_t i) {
          return c < coordCols ? coord.iraw[i] : ibuf[i * v.cols + (c - coordCols)];
        });
    }
    table.endBatch(n);
    // Past the memory budget: finish() says so
    if(table.overBudget())
      break;
    if(!blockOnly)
      progress.set(first + n - begin, rows);
  }

  if(blockOnly && table.hasTime() && rows > 0
     && std::all_of(table.timeMissing().begin(), table.timeMissing().end(), [](uint8_t m) {
    return m != 0;
  }))
  {
    // A block without a row that has a time: no rows, not an error
    return std::make_shared<Dataset::Table>();
  }
  table.setOrder(recipe.order);
  return table.finish(recipe.rate > 0. ? recipe.rate : 1., error);
}

QString describeNetCDF(const std::exception& e);

//! The variable of @p recipe in @p f: its path, or the first one.
std::optional<Variable>
openNetCDFRecipe(const HighFive::File& f, const Dataset::Recipe& recipe, QString& error)
{
  QString name = recipe.sheetOrDataset;
  if(name.isEmpty())
  {
    const auto all = listVariables(f, error);
    if(all.empty())
      return std::nullopt;
    name = all.front().path;
  }
  return openVariable(f, name, error);
}

/**
 * @brief A streamed variable: blocks of rows read as hyperslabs of the
 * variable and of its coordinate.
 *
 * The file stays open. Its HDF5 objects are created, used and destroyed
 * under an HDF5Serial.
 */
class NetCDFRowSource final : public Dataset::BlockRowSource
{
public:
  std::optional<HighFive::File> file;
  std::optional<Variable> variable;
  Dataset::Recipe recipe;
  int64_t rows{};
  int64_t blockRows{1};

  ~NetCDFRowSource() override
  {
    HDF5Serial serial;
    variable.reset();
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
      return readVariable(*variable, recipe, begin, end, progress, error, serial, true);
    }
    catch(const std::exception& e)
    {
      error = describeNetCDF(e);
    }
    catch(...)
    {
      error = QObject::tr("The NetCDF file could not be read");
    }
    return {};
  }
};

bool isNetCDF3(const QString& file)
{
  QFile f{file};
  if(!f.open(QIODevice::ReadOnly))
    return false;
  const auto head = f.read(4);
  return head.size() == 4 && head.startsWith("CDF")
         && (head[3] == 1 || head[3] == 2 || head[3] == 5);
}

QString netCDF3Error()
{
  return QObject::tr("NetCDF-3 is not supported. Convert with: nccopy -k nc4");
}

std::optional<Dataset::Probe>
probeNetCDF(const QString& file, const Dataset::Recipe* hint, QString& error)
{
  if(isNetCDF3(file))
  {
    error = netCDF3Error();
    return std::nullopt;
  }
  HDF5Serial serial;
  HighFive::SilenceHDF5 silence;
  const HighFive::File f{encodeNetCDFPath(file), HighFive::File::ReadOnly};
  const auto parts = listVariables(f, error);
  if(parts.empty())
    return std::nullopt;

  Dataset::Recipe r;
  r.format = QStringLiteral("netcdf");
  r.maxRows = 64;

  Dataset::Progress progress;
  std::optional<Variable> v;
  const auto readPart = [&](const HDF5Part& p, QString& e) -> Dataset::TablePtr {
    r.sheetOrDataset = p.path;
    v = openVariable(f, p.path, e);
    return v ? readVariable(*v, r, 0, rowsRead(*v, r), progress, e, serial) : nullptr;
  };
  Dataset::TablePtr t;
  const auto asked = std::ranges::find_if(parts, [&](const HDF5Part& p) {
    return hint && p.path == hint->sheetOrDataset;
  });
  if(asked != parts.end())
    t = readPart(*asked, error);
  else
  {
    // The first, by path, that reads as a table
    std::vector<const HDF5Part*> order;
    order.reserve(parts.size());
    for(const auto& p : parts)
      order.push_back(&p);
    std::ranges::stable_partition(order, &HDF5Part::readable);
    t = firstThatReads(order, error, readPart);
  }
  if(!t)
    return std::nullopt;
  auto p = Dataset::detail::probeColumnar(*t, plansOf(*v), r.format);
  p.suggested.sheetOrDataset = r.sheetOrDataset;
  namesAndDetails(parts, p.parts, p.partDetails);
  return p;
}

QString describeNetCDF(const std::exception& e)
{
  return QObject::tr("The NetCDF file could not be read (%1)")
      .arg(QString::fromUtf8(e.what()));
}

/// CF time units ///
char lowerAscii(char c) noexcept
{
  return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

bool iequal(std::string_view a, std::string_view b) noexcept
{
  return a.size() == b.size()
         && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
    return lowerAscii(x) == lowerAscii(y);
  });
}

std::string_view trimmed(std::string_view s) noexcept
{
  while(!s.empty() && (s.front() == ' ' || s.front() == '\t'))
    s.remove_prefix(1);
  while(!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\0'))
    s.remove_suffix(1);
  return s;
}

// Howard Hinnant's days_from_civil
constexpr int64_t civilDays(int64_t y, unsigned m, unsigned d) noexcept
{
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

//! Days since 1970-01-01 of a date of the Julian calendar
constexpr int64_t julianDays(int64_t y, unsigned m, unsigned d) noexcept
{
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 3) / 4;
  const unsigned yoe = static_cast<unsigned>(y - era * 4);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  return era * 1461 + static_cast<int64_t>(yoe * 365 + doy) - 719470;
}
static_assert(julianDays(1582, 10, 4) + 1 == civilDays(1582, 10, 15));

struct Scanner
{
  std::string_view s;
  std::size_t i{};
  bool done() const noexcept { return i >= s.size(); }
  char peek() const noexcept { return done() ? '\0' : s[i]; }
  bool eat(char c) noexcept
  {
    if(peek() != c)
      return false;
    i++;
    return true;
  }
  //! 1 to `max` digits
  bool number(int64_t& out, int max) noexcept
  {
    out = 0;
    int n = 0;
    while(n < max && peek() >= '0' && peek() <= '9')
    {
      out = out * 10 + (s[i++] - '0');
      n++;
    }
    return n > 0;
  }
  void spaces() noexcept
  {
    while(peek() == ' ')
      i++;
  }
};

//! "2024-1-1", "2024-01-01 00:00:00.5", "1970-01-01T00:00:00Z", "... UTC",
//! "... +02:00": the epoch of a CFTimeUnit. @p mixed: the calendar is the
//! Julian one before 1582-10-15.
std::optional<CFTimeUnit> parseCFDate(std::string_view str, bool mixed) noexcept
{
  Scanner c{trimmed(str)};
  const bool negative = c.eat('-');
  int64_t y{}, mo{}, d{};
  if(!c.number(y, 6) || !c.eat('-') || !c.number(mo, 2) || !c.eat('-') || !c.number(d, 2))
    return std::nullopt;
  if(negative)
    y = -y;
  if(mo < 1 || mo > 12 || d < 1 || d > 31)
    return std::nullopt;

  int64_t h{}, mi{}, sec{}, frac{};
  if(c.eat('T') || c.eat(' '))
  {
    c.spaces();
    if(!c.done() && c.peek() >= '0' && c.peek() <= '9')
    {
      if(!c.number(h, 2) || !c.eat(':') || !c.number(mi, 2))
        return std::nullopt;
      if(c.eat(':'))
      {
        if(!c.number(sec, 2))
          return std::nullopt;
        if(c.eat('.'))
        {
          int64_t scale = 100'000'000;
          while(c.peek() >= '0' && c.peek() <= '9')
          {
            frac += (c.s[c.i++] - '0') * scale;
            scale /= 10;
          }
        }
      }
    }
  }
  if(h > 24 || mi > 59 || sec > 60)
    return std::nullopt;

  c.spaces();
  int64_t offsetMin = 0;
  const auto rest = c.s.substr(c.i);
  if(rest.empty() || iequal(rest, "z") || iequal(rest, "utc") || iequal(rest, "gmt"))
  {
  }
  else if(c.peek() == '+' || c.peek() == '-')
  {
    const int sign = c.peek() == '-' ? -1 : 1;
    c.i++;
    int64_t oh{}, om{};
    if(!c.number(oh, 2))
      return std::nullopt;
    if(c.eat(':'))
    {
      if(!c.number(om, 2))
        return std::nullopt;
    }
    else
      c.number(om, 2);
    c.spaces();
    if(!c.done())
      return std::nullopt;
    offsetMin = sign * (oh * 60 + om);
  }
  else
    return std::nullopt;

  const bool julian = mixed && (y * 10000 + mo * 100 + d) < 15821015;
  const int64_t days = julian ? julianDays(y, unsigned(mo), unsigned(d))
                              : civilDays(y, unsigned(mo), unsigned(d));
  const int64_t inDay
      = (h * 3600 + (mi - offsetMin) * 60 + sec) * int64_t(1'000'000'000) + frac;
  int64_t ns{};
  if(Dataset::detail::mul_overflow(days, nsPerCFDay, &ns)
     || Dataset::detail::add_overflow(ns, inDay, &ns))
    return CFTimeUnit{0, inDay, days};
  return CFTimeUnit{0, ns, 0};
}

std::optional<int64_t> cfUnitNs(std::string_view u) noexcept
{
  for(std::string_view n : {"days", "day", "d"})
    if(iequal(u, n))
      return 86'400'000'000'000;
  for(std::string_view n : {"hours", "hour", "hrs", "hr", "h"})
    if(iequal(u, n))
      return 3'600'000'000'000;
  for(std::string_view n : {"minutes", "minute", "mins", "min"})
    if(iequal(u, n))
      return 60'000'000'000;
  for(std::string_view n : {"seconds", "second", "secs", "sec", "s"})
    if(iequal(u, n))
      return 1'000'000'000;
  for(std::string_view n : {"milliseconds", "millisecond", "msecs", "msec", "ms"})
    if(iequal(u, n))
      return 1'000'000;
  for(std::string_view n : {"microseconds", "microsecond", "usecs", "usec", "us"})
    if(iequal(u, n))
      return 1'000;
  for(std::string_view n : {"nanoseconds", "nanosecond", "nsecs", "nsec", "ns"})
    if(iequal(u, n))
      return 1;
  return std::nullopt;
}
}

std::optional<CFTimeUnit> parseCFTimeUnit(std::string_view units, std::string_view calendar)
{
  calendar = trimmed(calendar);
  if(!calendar.empty() && !iequal(calendar, "standard") && !iequal(calendar, "gregorian")
     && !iequal(calendar, "proleptic_gregorian"))
    return std::nullopt;

  units = trimmed(units);
  const auto sp = units.find(' ');
  if(sp == std::string_view::npos)
    return std::nullopt;
  const auto unit = cfUnitNs(units.substr(0, sp));
  auto rest = trimmed(units.substr(sp + 1));
  if(!unit || rest.size() < 6 || !iequal(rest.substr(0, 6), "since "))
    return std::nullopt;
  auto res = parseCFDate(rest.substr(6), !iequal(calendar, "proleptic_gregorian"));
  if(res)
    res->unitNs = *unit;
  return res;
}

std::vector<QString> listNetCDFVariables(const QString& file, QString& error)
{
  if(isNetCDF3(file))
  {
    error = netCDF3Error();
    return {};
  }
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodeNetCDFPath(file), HighFive::File::ReadOnly};
    std::vector<QString> names;
    for(auto& p : listVariables(f, error))
      names.push_back(std::move(p.path));
    return names;
  }
  catch(const std::exception& e)
  {
    error = describeNetCDF(e);
  }
  catch(...)
  {
    error = QObject::tr("The NetCDF file could not be read");
  }
  return {};
}

QString NetCDFReader::format() const noexcept
{
  return QStringLiteral("netcdf");
}

QSet<QString> NetCDFReader::extensions() const noexcept
{
  return {QStringLiteral("nc"), QStringLiteral("nc4"), QStringLiteral("netcdf")};
}

std::optional<Dataset::Probe> NetCDFReader::probe(const QString& path, QString& error) const
{
  try
  {
    return probeNetCDF(path, nullptr, error);
  }
  catch(const std::exception& e)
  {
    error = describeNetCDF(e);
  }
  catch(...)
  {
    error = QObject::tr("The NetCDF file could not be read");
  }
  return std::nullopt;
}

std::optional<Dataset::Probe> NetCDFReader::reprobe(
    const QString& path, const Dataset::Recipe& hint, QString& error) const
{
  try
  {
    return probeNetCDF(path, &hint, error);
  }
  catch(const std::exception& e)
  {
    error = describeNetCDF(e);
  }
  catch(...)
  {
    error = QObject::tr("The NetCDF file could not be read");
  }
  return std::nullopt;
}

std::optional<int64_t>
NetCDFReader::timeSpan(const QString& path, const Dataset::Recipe& recipe) const
{
  if(recipe.timeColumn < 0 || isNetCDF3(path))
    return std::nullopt;
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodeNetCDFPath(path), HighFive::File::ReadOnly};
    QString error;
    QString name = recipe.sheetOrDataset;
    if(name.isEmpty())
    {
      const auto all = listVariables(f, error);
      if(all.empty())
        return std::nullopt;
      name = all.front().path;
    }
    auto v = openVariable(f, name, error);
    const int tc = recipe.timeColumn;
    if(!v || tc >= v->fileColumns())
      return std::nullopt;

    // Every row, by blocks: they need not be in time order. The rows of the
    // variable are read whole. Past the bound on the cells read, the span is
    // not known, but for a coordinate: monotonic (CF), it is that of its first
    // and last rows that have a time.
    const int64_t rows = recipe.maxRows >= 0 ? std::min(recipe.maxRows, v->rows) : v->rows;
    const bool coordinate = tc < v->coordColumns();
    const int64_t window = coordinate ? 1 << 16 : 4096;
    int64_t cells{};
    if(!coordinate
       && (Dataset::detail::mul_overflow(rows, std::max<int64_t>(1, v->cols), &cells)
           || cells > Dataset::detail::spanScanRows))
      return std::nullopt;
    std::optional<int64_t> lo, hi;
    CoordBlock coord;
    std::vector<double> buf;
    const bool exactTime = exactTimeColumn(*v, tc);
    std::vector<int64_t> itime;
    auto scan = [&](int64_t first, int64_t count) {
      if(tc < v->coordColumns())
        coord.read(*v, first, count);
      else
      {
        buf.resize(std::size_t(count * v->cols));
        readValues(*v, first, count, buf.data());
        if(exactTime)
          readTimeColumn(*v, tc, first, count, itime);
      }
      for(int64_t i = 0; i < count; i++)
      {
        std::optional<int64_t> t;
        if(tc < v->coordColumns())
          t = coord.time(*v, i, Dataset::TimeFormat::of(recipe));
        else if(const double raw = buf[i * v->cols + tc - v->coordColumns()];
                !v->cf.isMissing(raw))
          t = exactTime ? Dataset::toNanoseconds(itime[i], Dataset::TimeFormat::of(recipe))
                        : Dataset::toNanoseconds(
                            v->cf.unpack(raw), Dataset::TimeFormat::of(recipe));
        if(t)
        {
          lo = lo ? std::min(*lo, *t) : *t;
          hi = hi ? std::max(*hi, *t) : *t;
        }
      }
    };
    if(coordinate && rows > Dataset::detail::spanScanRows)
    {
      const int64_t last = std::min(rows, v->coordRows);
      scan(0, std::min(last, window));
      const int64_t first = std::max(window, last - window);
      if(first < last)
        scan(first, last - first);
    }
    else
    {
      for(int64_t first = 0; first < rows; first += window)
        scan(first, std::min(window, rows - first));
    }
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
NetCDFReader::memoryEstimate(const QString& path, const Dataset::Recipe& recipe) const
{
  if(isNetCDF3(path))
    return 0;
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodeNetCDFPath(path), HighFive::File::ReadOnly};
    QString error;
    auto v = openNetCDFRecipe(f, recipe, error);
    if(!v)
      return 0;
    const auto cols = Dataset::detail::selectedColumns(recipe, v->fileColumns());
    return variableBytes(*v, cols, recipe.timeColumn >= 0, rowsRead(*v, recipe));
  }
  catch(...)
  {
  }
  return 0;
}

Dataset::StreamPtr NetCDFReader::openStream(
    const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error) const
{
  if(isNetCDF3(path))
  {
    error = netCDF3Error();
    return {};
  }
  try
  {
    auto src = std::make_shared<NetCDFRowSource>();
    {
      HDF5Serial serial;
      HighFive::SilenceHDF5 silence;
      src->file.emplace(encodeNetCDFPath(path), HighFive::File::ReadOnly);
      src->variable = openNetCDFRecipe(*src->file, recipe, error);
      if(!src->variable)
        return {};
      if(recipe.timeColumn >= src->variable->fileColumns())
      {
        error = QObject::tr("No time column %1").arg(recipe.timeColumn);
        return {};
      }
    }
    src->recipe = recipe;
    src->rows = rowsRead(*src->variable, recipe);
    src->blockRows = blockRows > 0
                         ? blockRows
                         : std::max<int64_t>(64, (1 << 16) / src->variable->fileColumns());
    const int64_t blocks = (src->rows + src->blockRows - 1) / src->blockRows;
    const int64_t rows = src->rows;
    // The blocks stop at the rows of the recipe: no limit within one
    auto s = Dataset::BlockRowSource::index(
        std::move(src), blocks, -1, rows, recipe.order, progress, error);
    if(s && s->schema.rows == 0 && rows > 0 && recipe.timeColumn >= 0)
    {
      error = QObject::tr("No cell of the time column is a time");
      return {};
    }
    return s;
  }
  catch(const std::bad_alloc&)
  {
    error = QObject::tr("Not enough memory to index the NetCDF file");
  }
  catch(const std::exception& e)
  {
    error = describeNetCDF(e);
  }
  catch(...)
  {
    error = QObject::tr("The NetCDF file could not be read");
  }
  return {};
}

Dataset::TablePtr NetCDFReader::read(
    const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error) const
{
  if(isNetCDF3(path))
  {
    error = netCDF3Error();
    return {};
  }
  try
  {
    HDF5Serial serial;
    HighFive::SilenceHDF5 silence;
    const HighFive::File f{encodeNetCDFPath(path), HighFive::File::ReadOnly};
    QString name = recipe.sheetOrDataset;
    if(name.isEmpty())
    {
      const auto all = listVariables(f, error);
      if(all.empty())
        return {};
      name = all.front().path;
    }
    auto v = openVariable(f, name, error);
    if(!v)
      return {};
    return readVariable(*v, recipe, 0, rowsRead(*v, recipe), progress, error, serial);
  }
  catch(const std::bad_alloc&)
  {
    error = QObject::tr("Not enough memory to read the NetCDF file");
  }
  catch(const std::exception& e)
  {
    error = describeNetCDF(e);
  }
  catch(...)
  {
    error = QObject::tr("The NetCDF file could not be read");
  }
  return {};
}
}
