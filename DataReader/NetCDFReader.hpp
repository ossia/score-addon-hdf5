#pragma once
#include <Dataset/Reader.hpp>

#include <QString>

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace DataReader
{
/**
 * @brief The variables of a NetCDF-4 file that read as a table: numbers in
 * one or two dimensions, by path, group by group. Coordinate variables (the
 * dimension scales) are not listed: they go with the variables they index.
 *
 * Empty (and `error` set) when there is none or the file cannot be read.
 */
std::vector<QString> listNetCDFVariables(const QString& file, QString& error);

//! A CF time unit, "<unit> since <date>": the unit in nanoseconds, the date
//! epochNs nanoseconds after epochDays days since the Unix epoch. The days are
//! 0 unless the nanoseconds alone do not hold the date (years 1677 to 2262).
struct CFTimeUnit
{
  int64_t unitNs{};
  int64_t epochNs{};
  int64_t epochDays{};
};

/**
 * @brief "days since 1970-01-01", "hours since 2024-1-1 00:00:00",
 * "seconds since 1970-01-01T00:00:00Z", with "UTC" or an offset. Only the
 * standard, gregorian and proleptic_gregorian calendars (an empty one is
 * standard): nullopt for the others, and for what is not a time unit. In the
 * standard (gregorian) calendar dates before 1582-10-15 are Julian ones.
 */
std::optional<CFTimeUnit> parseCFTimeUnit(std::string_view units, std::string_view calendar);

/**
 * @brief NetCDF-4 files (.nc, .nc4, .netcdf) as Datasets: one variable, by
 * path in Recipe::sheetOrDataset (empty: the first one listNetCDFVariables
 * gives).
 *
 * The columns of a variable are, in this order, its coordinate variable along
 * its first dimension when it has one, then the variable: one column, or one
 * per index of its second dimension, "<name>_<index>".
 *
 * The CF conventions are applied, `_Unsigned` first: values equal to `_FillValue` (or the
 * default fill value of their type) or `missing_value`, or outside
 * `valid_range` / `valid_min` / `valid_max`, are missing; the others are
 * unpacked with `scale_factor` and `add_offset`; `units` is the unit of the
 * column. A coordinate in CF time units ("<unit> since <date>", standard or
 * (proleptic) gregorian calendar) is a time column of dates, read as such
 * whatever Recipe::timeUnit says; in another calendar it is read as numbers.
 *
 * NetCDF-3 "classic" files are not HDF5 files: they are refused.
 */
class NetCDFReader final : public Dataset::Reader
{
  SCORE_CONCRETE("5d9b3e7a-2c41-4f8e-b6a0-91e4c7d2f358")
public:
  QString format() const noexcept override;
  QSet<QString> extensions() const noexcept override;
  std::optional<Dataset::Probe> probe(const QString& path, QString& error) const override;
  std::optional<Dataset::Probe>
  reprobe(const QString& path, const Dataset::Recipe& hint, QString& error) const override;
  //! From every row, up to Dataset::detail::spanScanRows cells read. A longer
  //! coordinate: from its first and last rows, as CF has it monotonic.
  std::optional<int64_t>
  timeSpan(const QString& path, const Dataset::Recipe& recipe) const override;
  Dataset::TablePtr read(
      const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
      QString& error) const override;
  //! rows × the bytes of a row in memory, from the dimensions.
  int64_t
  memoryEstimate(const QString& path, const Dataset::Recipe& recipe) const override;
  bool canStream() const noexcept override { return true; }
  //! The shape and type of the datasets
  bool columnsFromMetadata() const noexcept override { return true; }
  //! The times read in one pass; a range of rows is then read from the
  //! blocks of rows that hold it, as hyperslabs of the variable and its
  //! coordinate.
  Dataset::StreamPtr openStream(
      const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
      QString& error) const override;

  //! Rows of a block read when streaming; 0: about 64 Ki values.
  int64_t blockRows{};
};
}
