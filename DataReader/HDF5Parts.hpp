#pragma once
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <QLocale>
#include <QObject>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <vector>

namespace DataReader
{
//! More columns than this do not read as a table
inline constexpr int64_t maxPartColumns = 65536;

//! A dataset or variable of numbers in one or two dimensions: a table that an
//! HDF5 or NetCDF file holds among others.
struct HDF5Part
{
  QString path;
  int64_t rows{};
  //! 1 for a dataset of one dimension
  int64_t columns{1};
  bool twoD{};
  //! "float64", "uint32"
  QString type;

  int64_t values() const noexcept { return rows * columns; }
  bool readable() const noexcept { return columns > 0 && columns <= maxPartColumns; }
};

//! "float64", "int16", "uint32": an HDF5 type of integers or floats.
inline QString numberTypeName(const HighFive::DataType& t)
{
  const auto bits = qulonglong(t.getSize() * 8);
  if(t.getClass() == HighFive::DataTypeClass::Float)
    return QStringLiteral("float%1").arg(bits);
  return (H5Tget_sign(t.getId()) == H5T_SGN_2 ? QStringLiteral("int%1")
                                               : QStringLiteral("uint%1"))
      .arg(bits);
}

//! A numeric dataset of one or two dimensions as a part, @p dims its
//! dimensions.
inline HDF5Part
makePart(std::string path, const std::vector<std::size_t>& dims, const HighFive::DataType& t)
{
  HDF5Part p;
  p.path = QString::fromStdString(path);
  p.rows = dims.empty() ? 0 : int64_t(dims[0]);
  p.twoD = dims.size() == 2;
  p.columns = p.twoD ? int64_t(dims[1]) : 1;
  p.type = numberTypeName(t);
  return p;
}

//! What a part holds, for the user choosing one: "131,072 rows, float64",
//! "20,000 rows × 64 columns, float32".
inline QString describePart(const HDF5Part& p)
{
  const QLocale locale;
  const QString rows = p.rows == 1 ? QObject::tr("1 row")
                                   : QObject::tr("%1 rows").arg(locale.toString(p.rows));
  if(!p.twoD)
    return QObject::tr("%1, %2").arg(rows, p.type);
  const QString cols = p.columns == 1
                           ? QObject::tr("1 column")
                           : QObject::tr("%1 columns").arg(locale.toString(p.columns));
  return QObject::tr("%1 × %2, %3").arg(rows, cols, p.type);
}

//! The names of @p parts, and what each holds.
inline void namesAndDetails(
    const std::vector<HDF5Part>& parts, std::vector<QString>& names,
    std::vector<QString>& details)
{
  names.clear();
  details.clear();
  names.reserve(parts.size());
  details.reserve(parts.size());
  for(const auto& p : parts)
  {
    names.push_back(p.path);
    details.push_back(describePart(p));
  }
}

//! What @p read makes of the first of @p parts it can read, a few tried; when
//! none, the @p error is that of the first.
template <typename Read>
auto firstThatReads(
    const std::vector<const HDF5Part*>& parts, QString& error, Read read)
    -> decltype(read(*parts.front(), error))
{
  constexpr std::size_t maxTried = 64;
  const std::size_t n = std::min(parts.size(), maxTried);
  for(std::size_t i = 0; i < n; i++)
  {
    QString e;
    try
    {
      if(auto t = read(*parts[i], e))
      {
        error.clear();
        return t;
      }
    }
    catch(const std::exception& ex)
    {
      e = QObject::tr("%1 could not be read (%2)")
              .arg(parts[i]->path, QString::fromUtf8(ex.what()));
    }
    if(i == 0)
      error = e;
  }
  return {};
}
}
