#pragma once
#include <Dataset/Reader.hpp>

#include <QString>

#include <cstdint>
#include <optional>
#include <vector>

namespace DataReader
{
//! A worksheet of an .xlsx workbook: its name as shown on its tab, and the
//! path of its XML inside the archive.
struct XLSXSheet
{
  QString name;
  QString member;
};

/**
 * @brief The visible worksheets of an .xlsx file, in tab order.
 *
 * Hidden sheets and chart sheets are left out. Empty (and `error` set) when
 * the file is not a workbook that can be read.
 */
std::vector<XLSXSheet> listXLSXSheets(const QString& file, QString& error);

//! What a number format shows a cell's number as.
enum class XLSXNumberFormat : uint8_t
{
  Number,
  //! A date without time of day (yyyy-mm-dd, mmm yy): the number counts days
  //! since the epoch of the workbook
  Date,
  //! A date and a time of day (m/d/yy h:mm)
  DateTime,
  //! A time of day or a duration (h:mm, [h]:mm:ss, mm:ss.0): days, no date
  Time
};

/**
 * @brief What the format code of a number format shows, as Excel and openpyxl
 * read it: from the first section only; text in quotes, escaped characters
 * (\x, _x, *x) and bracketed parts ([Red], [$-409], [>=100]) are not tokens,
 * except the elapsed times [h], [mm], [ss]. y and d are dates; h, s, AM/PM
 * and elapsed times are times; m is a month unless a time token is there, then
 * minutes.
 */
XLSXNumberFormat classifyXLSXNumberFormat(QStringView code) noexcept;

/**
 * @brief An Excel date serial as nanoseconds since the Unix epoch, rounded to
 * the millisecond as Excel shows it.
 *
 * The 1900 system counts from 1899-12-30, the 1904 system from 1904-01-01.
 * In the 1900 system serials 1 to 59 are a day later than that count says:
 * Excel takes 1900 as a leap year, serial 60 being 1900-02-29, which did not
 * exist; it reads as 1900-02-28 here, as openpyxl reads it. nullopt when out
 * of the range of int64 nanoseconds (years 1677 to 2262) or not finite.
 */
std::optional<int64_t> excelSerialToNanoseconds(double serial, bool date1904) noexcept;

/**
 * @brief Excel workbooks (.xlsx, .xlsm) as Datasets: one worksheet, by name in
 * Recipe::sheetOrDataset (empty: the first one).
 *
 * skipRows counts the rows as Excel numbers them, blank ones included, as a
 * CSV reader counts lines; after them, rows that hold no value are skipped,
 * as blank lines of a CSV file. With a header, the first row left names the columns; a
 * column without a name is called by its letter. Cells read as they would in
 * a CSV file: numbers, text that spells a number, booleans; an error (#N/A)
 * or an empty cell is missing; other text makes its column text. A formula
 * gives the value saved with it.
 */
class XLSXReader final : public Dataset::Reader
{
  SCORE_CONCRETE("3f6b2d0e-9a4c-4e57-8d1f-2c7a5e9b0f84")
public:
  QString format() const noexcept override;
  QSet<QString> extensions() const noexcept override;
  std::optional<Dataset::Probe> probe(const QString& path, QString& error) const override;
  std::optional<Dataset::Probe>
  reprobe(const QString& path, const Dataset::Recipe& hint, QString& error) const override;
  Dataset::ParseSettings parseSettings() const noexcept override
  {
    return {.header = true, .skipRows = true};
  }
  //! The time column alone read, in workbooks up to spanFileLimit: the
  //! sheet's XML is read whole.
  std::optional<int64_t>
  timeSpan(const QString& path, const Dataset::Recipe& recipe) const override;
  Dataset::TablePtr read(
      const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
      QString& error) const override;

  //! The largest workbook whose time span is read: its sheets compress
  //! about tenfold.
  static constexpr int64_t spanFileLimit = 16 * 1024 * 1024;
};
}
