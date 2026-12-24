// The .xlsx reader on workbooks written the way Excel, LibreOffice and other
// writers lay them out: which sheets are listed, and each cell read into a
// Dataset table as the same text would be in a CSV file.

#include "XLSXTestWorkbook.hpp"

#include <DataReader/XLSXReader.hpp>

#include <ossia/math/safe_math.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <string>
#include <vector>

using namespace xlsx_test;
using Dataset::Recipe;
using Dataset::Table;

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

//! The floats of numeric column `c`; a missing cell is NaN, written -999 so
//! that vectors compare.
std::vector<float> column(const Table& t, std::size_t c)
{
  REQUIRE(c < t.columns.size());
  REQUIRE(t.columns[c].storage == Dataset::Storage::Numeric);
  std::vector<float> res;
  for(int64_t r = 0; r < t.rows; r++)
  {
    const float f = t.numeric(c, r)[0];
    res.push_back(ossia::safe_isnan(f) ? -999.f : f);
  }
  return res;
}

std::vector<std::string> names(const Table& t)
{
  std::vector<std::string> res;
  for(const auto& c : t.columns)
    res.push_back(c.name);
  return res;
}

Dataset::TablePtr
readSheet(const QString& file, Recipe recipe = {}, QString* errorOut = nullptr)
{
  DataReader::XLSXReader reader;
  recipe.format = reader.format();
  Dataset::Progress progress;
  QString error;
  auto t = reader.read(file, recipe, progress, error);
  if(errorOut)
    *errorOut = error;
  else
  {
    INFO(error.toStdString());
    REQUIRE(t);
    REQUIRE(t->valid());
  }
  return t;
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

  Recipe r;
  r.sheetOrDataset = QStringLiteral("Sightings");
  const auto table = readSheet(file, r);
  CHECK(names(*table) == std::vector<std::string>{"lat", "lon", "species", "group_size"});
  REQUIRE(table->rows == 2);
  CHECK(column(*table, 0) == std::vector<float>{4.17f, 3.2f});
  CHECK(column(*table, 1) == std::vector<float>{73.5f, 72.9f});
  // Text is a column of text, as in a CSV file
  CHECK(table->columns[2].storage == Dataset::Storage::Generic);
  CHECK(table->value(2, 0) == ossia::value{std::string("Spinner dolphin")});
  CHECK(table->value(2, 1) == ossia::value{std::string("Pilot whale")});
  CHECK(column(*table, 3) == std::vector<float>{40.f, 12.f});
  CHECK(table->columns[3].type == ossia::val_type::INT);

  // Without a sheet: the first tab
  const auto firstTab = readSheet(file);
  CHECK(names(*firstTab) == std::vector<std::string>{"other"});
  CHECK(column(*firstTab, 0) == std::vector<float>{99.f});

  // The probe lists both, for the import dialog to choose
  DataReader::XLSXReader reader;
  QString error;
  auto probe = reader.probe(file, error);
  REQUIRE(probe);
  CHECK(probe->parts == std::vector<QString>{"Effort", "Sightings"});
  CHECK(probe->suggested.sheetOrDataset == "Effort");
  CHECK(probe->suggested.format == "xlsx");
  CHECK(probe->names == std::vector<std::string>{"other"});
  Recipe hint = probe->suggested;
  hint.sheetOrDataset = QStringLiteral("Sightings");
  auto other = reader.reprobe(file, hint, error);
  REQUIRE(other);
  CHECK(other->suggested.sheetOrDataset == "Sightings");
  CHECK(other->names.size() == 4);
  REQUIRE(other->preview.size() == 2);
  CHECK(other->preview[1][2] == "Pilot whale");

  // A sheet that is not there is an error, not the first one
  r.sheetOrDataset = QStringLiteral("Nope");
  CHECK_FALSE(readSheet(file, r, &error));
  CHECK(error.contains("Nope"));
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

  const auto table = readSheet(file);
  CHECK(
      names(*table)
      == std::vector<std::string>{"time", "Column B", "group", "depth", "flag", "err"});
  REQUIRE(table->rows == 3);
  CHECK(column(*table, 0) == std::vector<float>{0.f, 1.f, 2.f});
  // A cell that is not there is missing
  CHECK(column(*table, 1) == std::vector<float>{1.5f, -999.f, 2.5f});
  // Shared strings: "7" is a number; "n/a" and an index past the end are no
  // value.
  CHECK(column(*table, 2) == std::vector<float>{7.f, -999.f, -999.f});
  CHECK(table->columns[2].type == ossia::val_type::INT);
  // A formula gives its saved value: a number, text that is one, or text,
  // which makes the column text.
  CHECK(table->columns[3].storage == Dataset::Storage::Generic);
  CHECK(table->value(3, 0) == ossia::value{12.5f});
  CHECK(table->value(3, 1) == ossia::value{std::string("deep")});
  CHECK(table->value(3, 2) == ossia::value{3.25f});
  // Booleans
  CHECK(table->columns[4].type == ossia::val_type::BOOL);
  CHECK(column(*table, 4) == std::vector<float>{1.f, 0.f, -999.f});
  // An error is no value; a non-finite number stays one
  CHECK(column(*table, 5)[0] == -999.f);
  CHECK(std::isinf(table->numeric(5, 1)[0]));
  CHECK(column(*table, 5)[2] == -999.f);

  // The column named time is suggested as the time
  DataReader::XLSXReader reader;
  QString error;
  auto probe = reader.probe(file, error);
  REQUIRE(probe);
  CHECK(probe->suggested.timeColumn == 0);
  CHECK(probe->parts == std::vector<QString>{"Data"});
  Recipe r = probe->suggested;
  const auto timed = readSheet(file, r);
  CHECK(timed->time == std::vector<int64_t>{0, 1'000'000'000, 2'000'000'000});
  CHECK(timed->columns.size() == 5);
}

TEST_CASE("an .xlsx row wider than its header names the extra columns", "[addons][xlsx]")
{
  Folder folder;
  const auto file = folder.oneSheet("wide.xlsx", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>a</t></is></c></row>
<row r="2"><c r="A2"><v>1</v></c><c r="C2"><v>3</v></c><c r="AB2"><v>28</v></c></row>)");

  const auto table = readSheet(file);
  REQUIRE(table->columns.size() == 28);
  CHECK(table->columns[0].name == "a");
  CHECK(table->columns[1].name == "Column B");
  CHECK(table->columns[2].name == "Column C");
  CHECK(table->columns[27].name == "Column AB");
  CHECK(column(*table, 0) == std::vector<float>{1.f});
  CHECK(column(*table, 1) == std::vector<float>{-999.f});
  CHECK(column(*table, 2) == std::vector<float>{3.f});
  CHECK(column(*table, 27) == std::vector<float>{28.f});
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

  const auto table = readSheet(file);
  CHECK(names(*table) == std::vector<std::string>{"v"});
  CHECK(column(*table, 0) == std::vector<float>{5.f});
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
    return readSheet(file);
  };
  auto check = [](const Dataset::TablePtr& table, int rows) {
    CHECK(names(*table) == std::vector<std::string>{"a", "b", "Column C"});
    REQUIRE(table->rows == rows);
    const auto a = column(*table, 0);
    const auto b = column(*table, 1);
    const auto c = column(*table, 2);
    bool same = true;
    for(int r = 0; r < rows; r++)
      same = same && a[r] == float(r + 1) && b[r] == float(2 * (r + 1))
             && c[r] == (r == rows - 1 ? 7.f : -999.f);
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
  auto readFirst = [&](const QString& file) { return readSheet(file, {}, &error); };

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

  SECTION("not a zip")
  {
    CHECK(!readFirst(folder.file("broken.xlsx", "not a zip")));
    checkError(error, folder);
    DataReader::XLSXReader reader;
    CHECK_FALSE(reader.probe(folder.file("broken2.xlsx", "PK\x03\x04 cut"), error));
    checkError(error, folder);
  }

  SECTION("it has no cells")
  {
    const auto file = folder.oneSheet("empty.xlsx", R"(<row r="1"/><row r="2"><c r="A2"/></row>)");
    CHECK(!readFirst(file));
    checkError(error, folder);
  }
}

TEST_CASE("an .xlsx sheet reads with skipped rows, without header", "[addons][xlsx]")
{
  Folder folder;
  // A title, an empty row, then the header and the data
  const auto file = folder.oneSheet("report.xlsx", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>Report of the week</t></is></c></row>
<row r="2"/>
<row r="3"><c r="A3" t="inlineStr"><is><t>t (ms)</t></is></c><c r="B3" t="inlineStr"><is><t>speed (m/s)</t></is></c><c r="C3" t="inlineStr"><is><t>note</t></is></c></row>
<row r="4"><c r="A4"><v>0</v></c><c r="B4"><v>1.5</v></c><c r="C4" t="inlineStr"><is><t>go</t></is></c></row>
<row r="5"><c r="A5"><v>250</v></c><c r="B5"><v>2.5</v></c></row>
<row r="6"><c r="A6"><v>500</v></c><c r="B6"><v>3.5</v></c><c r="C6" t="inlineStr"><is><t>stop</t></is></c></row>)");

  SECTION("the title skipped: the header names the columns, with their units")
  {
    Recipe r;
    r.skipRows = 1;
    const auto t = readSheet(file, r);
    CHECK(names(*t) == std::vector<std::string>{"t", "speed", "note"});
    CHECK(t->columns[0].unit == "ms");
    CHECK(t->columns[1].unit == "m/s");
    CHECK(column(*t, 1) == std::vector<float>{1.5f, 2.5f, 3.5f});

    // Times in milliseconds, only the second column, two rows at most
    r.timeColumn = 0;
    r.timeUnit = Dataset::TimeUnit::Milliseconds;
    r.columns = {1};
    r.maxRows = 2;
    const auto timed = readSheet(file, r);
    CHECK(names(*timed) == std::vector<std::string>{"speed"});
    CHECK(timed->time == std::vector<int64_t>{0, 250'000'000});
    CHECK(column(*timed, 0) == std::vector<float>{1.5f, 2.5f});
  }

  SECTION("no header: every row is data, columns by their letter")
  {
    Recipe r;
    r.header = false;
    r.skipRows = 1;
    const auto t = readSheet(file, r);
    CHECK(names(*t) == std::vector<std::string>{"Column A", "Column B", "Column C"});
    REQUIRE(t->rows == 4);
    CHECK(t->value(0, 0) == ossia::value{std::string("t (ms)")});
    CHECK(t->value(0, 1) == ossia::value{0});
  }

  SECTION("the probe follows the hint, and says a header of text may be data")
  {
    DataReader::XLSXReader reader;
    QString error;
    auto p = reader.probe(file, error);
    REQUIRE(p);
    // "Report of the week" as the header of a column of text
    CHECK(p->names.size() == 3);
    CHECK(p->headerAmbiguous);

    Recipe hint = p->suggested;
    hint.skipRows = 1;
    p = reader.reprobe(file, hint, error);
    REQUIRE(p);
    CHECK(p->suggested.skipRows == 1);
    CHECK(p->names == std::vector<std::string>{"t (ms)", "speed (m/s)", "note"});
    CHECK_FALSE(p->headerAmbiguous);
    CHECK(p->suggested.timeColumn == 0);
    CHECK(p->suggested.timeUnit == Dataset::TimeUnit::Milliseconds);
    REQUIRE(p->preview.size() == 3);
    CHECK(p->preview[1][2].empty());
  }
}

TEST_CASE("an .xlsx skips the rows Excel numbers, blank ones included", "[addons][xlsx]")
{
  Folder folder;
  // As the EIA's Monthly Energy Review: a title and notes over rows 1 to 10,
  // blank rows among them, absent from the sheet (2, 8, 10) or there without
  // a value (5); the header on row 11
  const auto file = folder.oneSheet("mer.xlsx", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>Table 7.2b Electricity Net Generation</t></is></c></row>
<row r="3"><c r="A3" t="inlineStr"><is><t>Release Date</t></is></c><c r="B3"><v>45000</v></c></row>
<row r="4"><c r="A4" t="inlineStr"><is><t>Next Update</t></is></c><c r="B4"><v>45030</v></c></row>
<row r="5"/>
<row r="6"><c r="A6" t="inlineStr"><is><t>Source: EIA</t></is></c></row>
<row r="7"><c r="A7" t="inlineStr"><is><t>Units: GWh</t></is></c></row>
<row r="9"><c r="A9"><v>67387.612</v></c><c r="B9" t="inlineStr"><is><t>Not Available</t></is></c></row>
<row r="11"><c r="A11" t="inlineStr"><is><t>Month</t></is></c><c r="B11" t="inlineStr"><is><t>Coal</t></is></c><c r="C11" t="inlineStr"><is><t>Nuclear</t></is></c></row>
<row r="12"><c r="A12"><v>1</v></c><c r="B12"><v>10</v></c><c r="C12"><v>20</v></c></row>
<row r="13"/>
<row r="14"><c r="A14"><v>2</v></c><c r="B14"><v>11</v></c><c r="C14"><v>21</v></c></row>)");

  Recipe r;
  r.skipRows = 10;
  const auto t = readSheet(file, r);
  CHECK(names(*t) == std::vector<std::string>{"Month", "Coal", "Nuclear"});
  // A blank row among the data is skipped, as a blank line of a CSV file
  CHECK(column(*t, 1) == std::vector<float>{10.f, 11.f});

  // The probe and its preview count them alike
  DataReader::XLSXReader reader;
  QString error;
  Recipe hint;
  hint.skipRows = 10;
  const auto p = reader.reprobe(file, hint, error);
  REQUIRE(p);
  CHECK(p->names == std::vector<std::string>{"Month", "Coal", "Nuclear"});

  // Fewer: the first row left with a value is the header
  r.skipRows = 8;
  CHECK(names(*readSheet(file, r)).front() == "67387.612");

  // Rows without a number count one after the other
  const auto plain = folder.oneSheet("plain.xlsx", R"(
<row><c t="inlineStr"><is><t>title</t></is></c></row>
<row/>
<row><c t="inlineStr"><is><t>a</t></is></c></row>
<row><c><v>1</v></c></row>)");
  r.skipRows = 2;
  const auto pt = readSheet(plain, r);
  CHECK(names(*pt) == std::vector<std::string>{"a"});
  CHECK(column(*pt, 0) == std::vector<float>{1.f});
}

TEST_CASE("an .xlsx time column of dates reads as times", "[addons][xlsx]")
{
  Folder folder;
  // A date written by a formula, and one as an ISO date cell
  const auto file = folder.oneSheet("dates.xlsx", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>date</t></is></c><c r="B1" t="inlineStr"><is><t>v</t></is></c></row>
<row r="2"><c r="A2" t="str"><v>2024-03-01T12:00:00Z</v></c><c r="B2"><v>1</v></c></row>
<row r="3"><c r="A3" t="d"><v>2024-03-01T12:00:01.5Z</v></c><c r="B3"><v>2</v></c></row>
<row r="4"><c r="A4" t="inlineStr"><is><t>not a date</t></is></c><c r="B4"><v>3</v></c></row>)");

  DataReader::XLSXReader reader;
  QString error;
  auto p = reader.probe(file, error);
  REQUIRE(p);
  CHECK(p->suggested.timeColumn == 0);
  CHECK(p->suggested.timeUnit == Dataset::TimeUnit::Iso8601);

  const auto t = readSheet(file, p->suggested);
  // The row without a date has no place in time
  REQUIRE(t->rows == 2);
  CHECK(t->time[1] - t->time[0] == 1'500'000'000);
  CHECK(column(*t, 0) == std::vector<float>{1.f, 2.f});
  CHECK(reader.timeSpan(file, p->suggested) == 1'500'000'000);
}

// A time going back: sorted, the rows move; as stored, they stay, the time
// that goes back playing at the one before it.
TEST_CASE("an .xlsx sheet of rows out of time order, sorted or as stored", "[addons][xlsx]")
{
  Folder folder;
  const auto file = folder.oneSheet("back.xlsx", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>t</t></is></c><c r="B1" t="inlineStr"><is><t>v</t></is></c></row>
<row r="2"><c r="A2"><v>0</v></c><c r="B2"><v>1</v></c></row>
<row r="3"><c r="A3"><v>2</v></c><c r="B3"><v>2</v></c></row>
<row r="4"><c r="A4"><v>1</v></c><c r="B4"><v>3</v></c></row>)");
  Dataset::Recipe r;
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::Seconds;
  const auto sorted = readSheet(file, r);
  CHECK(column(*sorted, 0) == std::vector<float>{1.f, 3.f, 2.f});
  r.order = Dataset::RowOrder::AsStored;
  const auto stored = readSheet(file, r);
  CHECK(column(*stored, 0) == std::vector<float>{1.f, 2.f, 3.f});
  CHECK(stored->time == std::vector<int64_t>{0, 2'000'000'000, 2'000'000'000});
}

TEST_CASE("an .xlsx read stops when cancelled", "[addons][xlsx]")
{
  Folder folder;
  QByteArray rows = R"(<row r="1"><c r="A1" t="inlineStr"><is><t>a</t></is></c></row>)";
  for(int r = 2; r < 5000; r++)
    rows += "<row r=\"" + QByteArray::number(r) + "\"><c r=\"A" + QByteArray::number(r)
            + "\"><v>1</v></c></row>";
  const auto file = folder.oneSheet("long.xlsx", rows);

  DataReader::XLSXReader reader;
  Dataset::Progress progress;
  progress.cancel = true;
  QString error;
  Recipe r;
  CHECK_FALSE(reader.read(file, r, progress, error));
  CHECK(!error.isEmpty());
}

TEST_CASE("an .xlsx time column of integers is exact", "[addons][xlsx]")
{
  Folder folder;
  // Nanoseconds that a double does not tell apart: a number cell, a shared
  // string and an inline string
  const QByteArray shared = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<sst xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" count="2" uniqueCount="2">
<si><t>t</t></si>
<si><t>1700000000000000001</t></si>
</sst>)";
  const QByteArray rows = R"(
<row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1" t="inlineStr"><is><t>v</t></is></c></row>
<row r="2"><c r="A2"><v>1700000000000000003</v></c><c r="B2"><v>3</v></c></row>
<row r="3"><c r="A3" t="s"><v>1</v></c><c r="B3"><v>1</v></c></row>
<row r="4"><c r="A4" t="inlineStr"><is><t> +1700000000000000000 </t></is></c><c r="B4"><v>0</v></c></row>)";
  const auto file = folder.zip(
      "stamps.xlsx",
      {{"xl/workbook.xml", workbook(R"(<sheet name="Data" sheetId="1" r:id="rId1"/>)")},
       {"xl/_rels/workbook.xml.rels",
        relationships(relationship("rId1", sheetRel, "worksheets/sheet1.xml"))},
       {"xl/sharedStrings.xml", shared},
       {"xl/worksheets/sheet1.xml", worksheet(rows)}});

  Recipe r;
  r.timeColumn = 0;
  r.timeUnit = Dataset::TimeUnit::EpochNanoseconds;
  const auto t = readSheet(file, r);
  REQUIRE(t->rows == 3);
  constexpr int64_t base = 1'700'000'000'000'000'000;
  CHECK(std::vector<int64_t>(t->time.begin(), t->time.end())
        == std::vector<int64_t>{base, base + 1, base + 3});
  CHECK(column(*t, 0) == std::vector<float>{0.f, 1.f, 3.f});
  DataReader::XLSXReader reader;
  CHECK(reader.timeSpan(file, r) == std::optional<int64_t>{3});
}
