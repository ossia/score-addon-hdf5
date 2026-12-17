#pragma once
#include <Dataset/Reader.hpp>

#include <QString>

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
  Dataset::TablePtr read(
      const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
      QString& error) const override;
};
}
