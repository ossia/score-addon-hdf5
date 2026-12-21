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
inline constexpr auto stylesRel
    = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles";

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

  //! `parts` (path in the archive, content) zipped into `name`, deflated at
  //! `level` (0: stored)
  QString zip(
      const QString& name, const std::vector<std::pair<QString, QByteArray>>& parts,
      int level = 6)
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
    REQUIRE(score::writeZipArchive(archive, entries, level, error));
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

  //! A workbook of one sheet "Data" holding `rows`, with these number
  //! formats (<numFmt>) and cell styles (the <xf> of <cellXfs>), its dates
  //! in the 1904 system when asked. The <xf> of <cellStyleXfs> and the
  //! <numFmt> of <dxfs> are no cell styles: a date format in each.
  QString styledSheet(
      const QString& name, const QByteArray& numFmts, const QByteArray& xfs,
      const QByteArray& rows, bool date1904 = false, int level = 6)
  {
    const QByteArray styles = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">
<numFmts>)" + numFmts + R"(</numFmts>
<cellStyleXfs count="2"><xf numFmtId="0"/><xf numFmtId="14"/></cellStyleXfs>
<cellXfs>)" + xfs + R"(</cellXfs>
<dxfs count="1"><dxf><numFmt numFmtId="170" formatCode="yyyy"/></dxf></dxfs>
</styleSheet>)";
    QByteArray wb = workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)");
    if(date1904)
      wb.replace("<sheets>", R"(<workbookPr date1904="1"/><sheets>)");
    // The styles part where only its relationship says, its target not clean
    return zip(
        name, {{"xl/workbook.xml", wb},
               {"xl/_rels/workbook.xml.rels",
                relationships(
                    relationship("rId1", sheetRel, "worksheets/sheet1.xml")
                    + relationship("rId2", stylesRel, "theme/../styles/main.xml"))},
               {"xl/styles/main.xml", styles},
               {"xl/worksheets/sheet1.xml", worksheet(rows)}},
        level);
  }

  //! A workbook of one sheet "Data" with these shared strings and styles
  //! parts: a header of shared strings 0 and 1 (day, name), then a row of a
  //! date of style 1 (2024-01-01) and shared string 2 (x). Whole, @p strings
  //! and @p styles are wholeStrings and wholeStyles.
  QString textAndDate(const QString& name, const QByteArray& strings, const QByteArray& styles)
  {
    const QByteArray rows
        = R"(<row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1" t="s"><v>1</v></c></row>)"
          R"(<row r="2"><c r="A2" s="1"><v>45292</v></c><c r="B2" t="s"><v>2</v></c></row>)";
    return zip(
        name, {{"xl/workbook.xml", workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
               {"xl/_rels/workbook.xml.rels",
                relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
               {"xl/sharedStrings.xml", strings},
               {"xl/styles.xml", styles},
               {"xl/worksheets/sheet1.xml", worksheet(rows)}});
  }
  static constexpr const char* wholeStrings
      = "<sst><si><t>day</t></si><si><t>name</t></si><si><t>x</t></si></sst>";
  static constexpr const char* wholeStyles
      = R"(<styleSheet><cellXfs><xf numFmtId="0"/><xf numFmtId="14"/></cellXfs></styleSheet>)";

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
