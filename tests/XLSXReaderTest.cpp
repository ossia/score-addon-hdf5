// The .xlsx reader on workbooks written the way Excel, LibreOffice and other
// writers lay them out: which sheets are listed, and each cell read as the
// same text would be in a CSV file.

#include "XLSXTestWorkbook.hpp"

#include <DataReader/XLSXReader.hpp>

#include <ossia/math/safe_math.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace xlsx_test;

namespace
{
//! A failure says what is wrong, not where the file is: the drop handler
//! shows which file the message is about.
void checkError(const QString& error, const Folder& folder)
{
  INFO(error.toStdString());
  CHECK(!error.isEmpty());
  CHECK(!error.contains(folder.dir.path()));
  CHECK(!error.contains(QStringLiteral(".xlsx")));
}

//! Column `c` of `table`: its values that belong to the table.
std::vector<float> column(const DataReader::Table& table, std::size_t c)
{
  const float* begin = table.values[c].origin();
  return {begin, begin + table.lengths[c]};
}

DataReader::Table readOnlySheet(const QString& file)
{
  QString error;
  const auto sheets = DataReader::listXLSXSheets(file, error);
  INFO(error.toStdString());
  REQUIRE(sheets.size() == 1);
  auto table = DataReader::readXLSXSheet(file, sheets[0], error);
  INFO(error.toStdString());
  REQUIRE(table);
  REQUIRE(table->titles.size() == table->lengths.size());
  return std::move(*table);
}
}

TEST_CASE("an .xlsx lists its visible worksheets in tab order", "[addons][xlsx]")
{
  Folder folder;
  // Relationships in another order than the tabs; one target absolute.
  const auto file = folder.zip(
      "sheets.xlsx",
      {{"xl/workbook.xml", workbook(R"(
<sheet name="Sightings" sheetId="1" r:id="rId3"/>
<sheet name="Notes" sheetId="2" state="hidden" r:id="rId1"/>
<sheet name="Chart" sheetId="3" r:id="rId4"/>
<sheet name="Linked" sheetId="4" r:id="rId5"/>
<sheet name="Secret" sheetId="5" state="veryHidden" r:id="rId6"/>
<sheet name="Effort" sheetId="6" state="visible" r:id="rId2"/>)")},
       {"xl/_rels/workbook.xml.rels",
        relationships(
            relationship("rId1", sheetRel, "worksheets/sheet1.xml")
            + relationship("rId2", sheetRel, "/xl/worksheets/sheet2.xml")
            + relationship("rId3", sheetRel, "worksheets/sheet3.xml")
            + relationship("rId4", chartRel, "chartsheets/sheet1.xml")
            + R"(<Relationship Id="rId5" Type=")" + sheetRel
            + R"(" Target="file:///C:/other.xlsx" TargetMode="External"/>)"
            + relationship("rId6", sheetRel, "worksheets/sheet4.xml"))},
       {"xl/worksheets/sheet1.xml", worksheet("")},
       {"xl/worksheets/sheet2.xml", worksheet("")},
       {"xl/worksheets/sheet3.xml", worksheet("")},
       {"xl/worksheets/sheet4.xml", worksheet("")}});

  QString error;
  const auto sheets = DataReader::listXLSXSheets(file, error);
  CHECK(error.isEmpty());
  REQUIRE(sheets.size() == 2);
  CHECK(sheets[0].name == u"Sightings");
  CHECK(sheets[0].member == u"xl/worksheets/sheet3.xml");
  CHECK(sheets[1].name == u"Effort");
  CHECK(sheets[1].member == u"xl/worksheets/sheet2.xml");
}

TEST_CASE("an .xlsx sheet of inline strings reads as a table", "[addons][xlsx]")
{
  Folder folder;
  const QByteArray first = R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>other</t></is></c></row>
<row r="2"><c r="A2"><v>99</v></c></row>)";
  const QByteArray second = R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>lat</t></is></c><c r="B1" t="inlineStr"><is><t>lon</t></is></c><c r="C1" t="inlineStr"><is><t>species</t></is></c><c r="D1" t="inlineStr"><is><t>group_size</t></is></c></row>
<row r="2"><c r="A2"><v>4.17</v></c><c r="B2"><v>73.5</v></c><c r="C2" t="inlineStr"><is><t>Spinner dolphin</t></is></c><c r="D2"><v>40</v></c></row>
<row r="3"><c r="A3"><v>3.2</v></c><c r="B3"><v>72.9</v></c><c r="C3" t="inlineStr"><is><t>Pilot whale</t></is></c><c r="D3"><v>12</v></c></row>)";
  const auto file = folder.zip(
      "two.xlsx",
      {{"xl/workbook.xml", workbook(R"(
<sheet name="Effort" sheetId="1" r:id="rId1"/>
<sheet name="Sightings" sheetId="2" r:id="rId2"/>)")},
       {"xl/_rels/workbook.xml.rels",
        relationships(
            relationship("rId1", sheetRel, "worksheets/sheet1.xml")
            + relationship("rId2", sheetRel, "worksheets/sheet2.xml"))},
       {"xl/worksheets/sheet1.xml", worksheet(first)},
       {"xl/worksheets/sheet2.xml", worksheet(second)}});

  QString error;
  const auto sheets = DataReader::listXLSXSheets(file, error);
  REQUIRE(sheets.size() == 2);
  const auto table = DataReader::readXLSXSheet(file, sheets[1], error);
  INFO(error.toStdString());
  REQUIRE(table);
  CHECK(table->titles == std::vector<std::string>{"lat", "lon", "species", "group_size"});
  REQUIRE(table->lengths.size() == 4);
  CHECK(column(*table, 0) == std::vector<float>{4.17f, 3.2f});
  CHECK(column(*table, 1) == std::vector<float>{73.5f, 72.9f});
  // Text is not a number: 0, as in a CSV file.
  CHECK(column(*table, 2) == std::vector<float>{0.f, 0.f});
  CHECK(column(*table, 3) == std::vector<float>{40.f, 12.f});
}

TEST_CASE("an .xlsx cell reads as its text would in a CSV file", "[addons][xlsx]")
{
  Folder folder;
  // 2: a number saved as text. 1: rich text runs and a phonetic hint.
  const QByteArray shared = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<sst xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" count="5" uniqueCount="5">
<si><t>time</t></si>
<si><r><t>gr</t></r><r><rPr><b/></rPr><t>oup</t></r><rPh sb="0" eb="1"><t>XX</t></rPh></si>
<si><t>7</t></si>
<si><t xml:space="preserve">  depth </t></si>
<si><t>n/a</t></si>
</sst>)";
  // No header in B. Row 3 missing; rows 5 and 6 hold no value; row 7's cells
  // have no reference and follow each other.
  const QByteArray rows = R"(
<row r="1"><c r="A1" t="s"><v>0</v></c><c r="C1" t="s"><v>1</v></c><c r="D1" t="s"><v>3</v></c><c r="E1" t="inlineStr"><is><t>flag</t></is></c><c r="F1" t="inlineStr"><is><t>err</t></is></c></row>
<row r="2"><c r="A2" t="n"><v>0</v></c><c r="B2"><v>1.5</v></c><c r="C2" t="s"><v>2</v></c><c r="D2"><f>A2*2</f><v>12.5</v></c><c r="E2" t="b"><v>1</v></c><c r="F2" t="e"><v>#N/A</v></c></row>
<row r="4"><c r="A4"><v>1</v></c><c r="C4" t="s"><v>4</v></c><c r="D4" t="str"><f>"deep"</f><v>deep</v></c><c r="E4" t="b"><v>0</v></c><c r="F4"><v>inf</v></c></row>
<row r="5"/>
<row r="6"><c r="A6" s="1"/></row>
<row r="7"><c><v>2</v></c><c><v>2.5</v></c><c t="s"><v>99</v></c><c t="str"><v>3.25</v></c></row>)";
  const auto file = folder.zip(
      "cells.xlsx",
      {{"xl/workbook.xml", workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
       {"xl/_rels/workbook.xml.rels",
        relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
       {"xl/sharedStrings.xml", shared},
       {"xl/worksheets/sheet1.xml", worksheet(rows)}});

  const auto table = readOnlySheet(file);
  CHECK(
      table.titles
      == std::vector<std::string>{"time", "Column B", "group", "depth", "flag", "err"});
  REQUIRE(table.lengths.size() == 6);
  CHECK(column(table, 0) == std::vector<float>{0.f, 1.f, 2.f});
  // A missing cell is an empty field: 0.
  CHECK(column(table, 1) == std::vector<float>{1.5f, 0.f, 2.5f});
  // Shared strings: "7" is a number, "n/a" and an index past the end are not.
  CHECK(column(table, 2) == std::vector<float>{7.f, 0.f, 0.f});
  // A formula gives its saved value; a text result that is a number is one.
  CHECK(column(table, 3) == std::vector<float>{12.5f, 0.f, 3.25f});
  CHECK(column(table, 4) == std::vector<float>{1.f, 0.f, 0.f});
  // An error is not a number; a non-finite number is a hole (NaN).
  REQUIRE(column(table, 5).size() == 3);
  CHECK(column(table, 5)[0] == 0.f);
  CHECK(ossia::safe_isnan(column(table, 5)[1]));
  CHECK(column(table, 5)[2] == 0.f);
}

TEST_CASE("an .xlsx row wider than its header names the extra columns", "[addons][xlsx]")
{
  Folder folder;
  const auto file = folder.oneSheet("wide.xlsx", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>a</t></is></c></row>
<row r="2"><c r="A2"><v>1</v></c><c r="C2"><v>3</v></c><c r="AB2"><v>28</v></c></row>)");

  const auto table = readOnlySheet(file);
  REQUIRE(table.lengths.size() == 28);
  CHECK(table.titles[0] == "a");
  CHECK(table.titles[1] == "Column B");
  CHECK(table.titles[2] == "Column C");
  CHECK(table.titles[27] == "Column AB");
  CHECK(column(table, 0) == std::vector<float>{1.f});
  CHECK(column(table, 1) == std::vector<float>{0.f});
  CHECK(column(table, 2) == std::vector<float>{3.f});
  CHECK(column(table, 27) == std::vector<float>{28.f});
}

TEST_CASE("an .xlsx with namespace prefixes reads the same", "[addons][xlsx]")
{
  Folder folder;
  const auto file = folder.zip(
      "prefixed.xlsx",
      {{"xl/workbook.xml",
        R"(<?xml version="1.0" encoding="UTF-8"?>
<x:workbook xmlns:x="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:rel="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><x:sheets><x:sheet name="P" sheetId="1" rel:id="rId1"/></x:sheets></x:workbook>)"},
       {"xl/_rels/workbook.xml.rels",
        relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
       {"xl/worksheets/sheet1.xml",
        R"(<?xml version="1.0" encoding="UTF-8"?>
<x:worksheet xmlns:x="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><x:sheetData>
<x:row r="1"><x:c r="A1" t="inlineStr"><x:is><x:t>v</x:t></x:is></x:c></x:row>
<x:row r="2"><x:c r="A2"><x:v>5</x:v></x:c></x:row>
</x:sheetData></x:worksheet>)"}});

  const auto table = readOnlySheet(file);
  CHECK(table.titles == std::vector<std::string>{"v"});
  CHECK(column(table, 0) == std::vector<float>{5.f});
}

TEST_CASE("an .xlsx sheet larger than its first allocation reads whole", "[addons][xlsx]")
{
  Folder folder;
  // `rows` data rows: A = r, B = 2r, and C only on the last row.
  auto sheet = [](const QByteArray& dimension, int rows) -> QByteArray {
    QByteArray xml = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">)";
    if(!dimension.isEmpty())
      xml += "<dimension ref=\"" + dimension + "\"/>";
    xml += R"(<sheetData><row r="1"><c r="A1" t="inlineStr"><is><t>a</t></is></c><c r="B1" t="inlineStr"><is><t>b</t></is></c></row>)";
    for(int r = 1; r <= rows; r++)
    {
      const QByteArray n = QByteArray::number(r + 1);
      xml += "<row r=\"" + n + "\"><c r=\"A" + n + "\"><v>" + QByteArray::number(r)
             + "</v></c><c r=\"B" + n + "\"><v>" + QByteArray::number(2 * r) + "</v></c>";
      if(r == rows)
        xml += "<c r=\"C" + n + "\"><v>7</v></c>";
      xml += "</row>";
    }
    return xml + "</sheetData></worksheet>";
  };
  auto read = [&](const QByteArray& dimension, int rows) {
    const auto file = folder.zip(
        "big.xlsx",
        {{"xl/workbook.xml", workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
         {"xl/_rels/workbook.xml.rels",
          relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
         {"xl/worksheets/sheet1.xml", sheet(dimension, rows)}});
    return readOnlySheet(file);
  };
  auto check = [](const DataReader::Table& table, int rows) {
    CHECK(table.titles == std::vector<std::string>{"a", "b", "Column C"});
    REQUIRE(table.lengths == std::vector<std::size_t>(3, rows));
    const auto a = column(table, 0);
    const auto b = column(table, 1);
    const auto c = column(table, 2);
    bool same = true;
    for(int r = 0; r < rows; r++)
      same = same && a[r] == float(r + 1) && b[r] == float(2 * (r + 1))
             && c[r] == (r == rows - 1 ? 7.f : 0.f);
    CHECK(same);
  };

  SECTION("no dimension") { check(read({}, 3000), 3000); }
  SECTION("a dimension smaller than the sheet") { check(read("A1:B3", 2500), 2500); }
  SECTION("a dimension larger than the sheet")
  {
    // The columns are the ones that hold a value, not the dimension's.
    check(read("A1:Z5000", 3), 3);
  }
  SECTION("a dimension too large to trust")
  {
    check(read("A1:Z1000000", 3), 3);
  }
}

TEST_CASE("a file that is not a readable workbook lists no sheet", "[addons][xlsx]")
{
  Folder folder;
  QString error;

  SECTION("not a zip")
  {
    const auto file = folder.file("broken.xlsx", "not a zip");
    CHECK(DataReader::listXLSXSheets(file, error).empty());
    checkError(error, folder);
  }

  SECTION("a zip without a workbook")
  {
    const auto file = folder.zip("other.xlsx", {{"hello.txt", "hello"}});
    CHECK(DataReader::listXLSXSheets(file, error).empty());
    checkError(error, folder);
  }

  SECTION("damaged relationships")
  {
    const auto file = folder.zip(
        "rels.xlsx",
        {{"xl/workbook.xml", workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
         {"xl/_rels/workbook.xml.rels", "<Relationships><Relationship Id=\"rId1\""}});
    CHECK(DataReader::listXLSXSheets(file, error).empty());
    checkError(error, folder);
  }

  SECTION("only hidden sheets")
  {
    const auto file = folder.zip(
        "hidden.xlsx",
        {{"xl/workbook.xml",
          workbook(R"(<sheet name="Data" sheetId="1" state="hidden" r:id="rId1"/>)")},
         {"xl/_rels/workbook.xml.rels",
          relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
         {"xl/worksheets/sheet1.xml", worksheet("")}});
    CHECK(DataReader::listXLSXSheets(file, error).empty());
    checkError(error, folder);
  }
}

TEST_CASE("a sheet that cannot be read gives no table", "[addons][xlsx]")
{
  Folder folder;
  QString error;
  auto readFirst = [&](const QString& file) {
    const auto sheets = DataReader::listXLSXSheets(file, error);
    INFO(error.toStdString());
    REQUIRE(sheets.size() == 1);
    return DataReader::readXLSXSheet(file, sheets[0], error);
  };

  SECTION("its part is missing")
  {
    const auto file = folder.zip(
        "missing.xlsx",
        {{"xl/workbook.xml", workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
         {"xl/_rels/workbook.xml.rels",
          relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))}});
    CHECK(!readFirst(file));
    checkError(error, folder);
  }

  SECTION("its XML is cut short")
  {
    const auto file = folder.oneSheet(
        "truncated.xlsx", R"(<row r="1"><c r="A1"><v>1</v></c></row><row r="2"><c r="A2"><v>)");
    CHECK(!readFirst(file));
    checkError(error, folder);
  }

  SECTION("it has no cells")
  {
    const auto file = folder.oneSheet("empty.xlsx", R"(<row r="1"/><row r="2"><c r="A2"/></row>)");
    CHECK(!readFirst(file));
    checkError(error, folder);
  }
}
