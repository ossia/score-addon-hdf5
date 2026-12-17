#pragma once
#include <DataReader/Table.hpp>

#include <QString>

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

//! One worksheet as a table. The first non-empty row is the header. Cells read
//! like CSV fields: number, else 0; non-finite -> NaN; bool -> 0/1;
//! formula -> cached value.
std::optional<Table>
readXLSXSheet(const QString& file, const XLSXSheet& sheet, QString& error);
}
