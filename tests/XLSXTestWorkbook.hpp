#pragma once
// Workbooks written by the tests themselves: each part is plain XML in the test,
// zipped with score's own writer, so no binary fixture is needed.

#include <score/tools/Zip.hpp>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <utility>
#include <vector>

namespace xlsx_test
{
inline constexpr auto sheetRel
    = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet";
inline constexpr auto chartRel
    = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/chartsheet";

//! <sheetData> rows inside the rest of a worksheet part
inline QByteArray worksheet(const QByteArray& rows)
{
  return R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetData>)"
         + rows + "</sheetData></worksheet>";
}

//! <sheet> elements inside the rest of a workbook part
inline QByteArray workbook(const QByteArray& sheets)
{
  return R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets>)"
         + sheets + "</sheets></workbook>";
}

//! <Relationship> elements inside the rest of a relationships part
inline QByteArray relationships(const QByteArray& rels)
{
  return R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">)"
         + rels + "</Relationships>";
}

inline QByteArray relationship(const char* id, const char* type, const char* target)
{
  return QByteArray("<Relationship Id=\"") + id + "\" Type=\"" + type + "\" Target=\""
         + target + "\"/>";
}

//! A folder of files written as archives, removed with the test
struct Folder
{
  QTemporaryDir dir;

  Folder() { REQUIRE(dir.isValid()); }

  //! `parts` (path in the archive, content) zipped into `name`
  QString zip(const QString& name, const std::vector<std::pair<QString, QByteArray>>& parts)
  {
    const QString root = dir.filePath(name + ".parts");
    std::vector<score::ZipEntry> entries;
    entries.reserve(parts.size());
    for(const auto& [member, content] : parts)
    {
      const QString path = root + '/' + member;
      REQUIRE(QDir{}.mkpath(QFileInfo{path}.absolutePath()));
      QFile f{path};
      REQUIRE(f.open(QIODevice::WriteOnly));
      REQUIRE(f.write(content) == content.size());
      entries.push_back({path, member});
    }
    const QString archive = dir.filePath(name);
    QString error;
    REQUIRE(score::writeZipArchive(archive, entries, 6, error));
    return archive;
  }

  //! A workbook with one visible sheet holding `rows`
  QString oneSheet(const QString& name, const QByteArray& rows)
  {
    return zip(
        name, {{"xl/workbook.xml",
                workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
               {"xl/_rels/workbook.xml.rels",
                relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
               {"xl/worksheets/sheet1.xml", worksheet(rows)}});
  }

  //! Any file, not an archive
  QString file(const QString& name, const QByteArray& content)
  {
    const QString path = dir.filePath(name);
    QFile f{path};
    REQUIRE(f.open(QIODevice::WriteOnly));
    REQUIRE(f.write(content) == content.size());
    return path;
  }
};
}
