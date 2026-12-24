#include "XLSXReader.hpp"

#include <score/tools/Zip.hpp>

#include <ossia/detail/hash_map.hpp>

#include <QDir>
#include <QObject>
#include <QXmlStreamReader>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <new>
#include <optional>

// An .xlsx file is a zip of XML parts (ECMA-376, SpreadsheetML):
//   xl/workbook.xml             the sheets, in tab order, each with a relationship id
//   xl/_rels/workbook.xml.rels  relationship id -> path of the sheet's XML
//   xl/sharedStrings.xml        the text of cells of type "s", by index (optional)
//   xl/worksheets/sheetN.xml    <sheetData><row><c r="B2" t="..."><v>...</v></c>
// Elements are matched by local name: files from different writers use
// different namespace prefixes.
namespace DataReader
{
namespace
{
const QString workbookPart = QStringLiteral("xl/workbook.xml");
const QString workbookRelsPart = QStringLiteral("xl/_rels/workbook.xml.rels");
const QString sharedStringsPart = QStringLiteral("xl/sharedStrings.xml");

//! "worksheets/sheet1.xml" or "/xl/worksheets/sheet1.xml" -> "xl/worksheets/sheet1.xml"
QString resolveTarget(const QString& target)
{
  if(target.startsWith('/'))
    return QDir::cleanPath(target.mid(1));
  return QDir::cleanPath(QStringLiteral("xl/") + target);
}

//! All the text of the element the reader is on (a <si> or an <is>): its
//! <t>, or the <t> of each of its runs. Phonetic hints (<rPh>) are not text
//! of the cell. Leaves the reader on the element's end.
QString readRichText(QXmlStreamReader& xml)
{
  QString text;
  int phonetic = 0;
  const auto depth_end = xml.name().toString();
  while(!xml.atEnd())
  {
    switch(xml.readNext())
    {
      case QXmlStreamReader::StartElement:
        if(xml.name() == u"rPh")
          phonetic++;
        else if(xml.name() == u"t" && phonetic == 0)
          text += xml.readElementText();
        break;
      case QXmlStreamReader::EndElement:
        if(xml.name() == u"rPh")
          phonetic--;
        else if(xml.name() == depth_end)
          return text;
        break;
      default:
        break;
    }
  }
  return text;
}

std::vector<QString> readSharedStrings(const QByteArray& data)
{
  std::vector<QString> strings;
  QXmlStreamReader xml{data};
  while(!xml.atEnd())
  {
    if(xml.readNext() == QXmlStreamReader::StartElement && xml.name() == u"si")
      strings.push_back(readRichText(xml));
  }
  return strings;
}

//! "AB12" -> 27 (0-based column). -1 when the reference has no column letters.
int columnOfReference(QStringView ref)
{
  int col = 0;
  int letters = 0;
  for(QChar c : ref)
  {
    const char16_t u = c.unicode();
    if(u >= 'A' && u <= 'Z')
      col = col * 26 + (u - 'A' + 1);
    else if(u >= 'a' && u <= 'z')
      col = col * 26 + (u - 'a' + 1);
    else
      break;
    if(++letters > 3) // XFD, column 16384, is the last one
      return -1;
  }
  return letters == 0 ? -1 : col - 1;
}

//! 0 -> "A", 27 -> "AB"
QString columnName(int col)
{
  QString name;
  for(int n = col + 1; n > 0; n = (n - 1) / 26)
    name.prepend(QChar(char16_t('A' + (n - 1) % 26)));
  return name;
}

//! "AB12" -> 12. -1 when the reference has no row number.
int rowOfReference(QStringView ref)
{
  qsizetype i = 0;
  while(i < ref.size() && ref[i].isLetter())
    i++;
  bool ok = false;
  const int row = ref.mid(i).toInt(&ok);
  return ok ? row : -1;
}

//! What a cell holds, read as the same text in a CSV file would be.
enum class Kind : uint8_t
{
  Missing,
  Number,
  Bool,
  Text
};

struct Cell
{
  int column{};
  Kind kind{Kind::Missing};
  bool integral{};
  //! An integer that a double does not hold exactly: in Sheet::integers
  bool wide{};
  double number{};
  //! Text: index in Sheet::texts. Wide integer: index in Sheet::integers.
  uint32_t text{};
};

//! The rows of a sheet that hold a value, after the skipped rows and the
//! header.
struct Sheet
{
  //! The header's cells, by column
  std::vector<std::string> header;
  std::vector<Cell> cells;
  //! Row r is cells[rows[r], rows[r + 1])
  std::vector<std::size_t> rows{0};
  //! The shared strings first, then the other text cells
  std::vector<std::string> texts;
  //! Integers past 2^53, exact
  std::vector<int64_t> integers;
  int columns{};

  int64_t rowCount() const noexcept { return int64_t(rows.size()) - 1; }
};

//! The integer spelled by a text that parseNumber read as integral
std::optional<int64_t> exactInteger(std::string_view s) noexcept
{
  while(!s.empty() && (s.front() == ' ' || s.front() == '\t'))
    s.remove_prefix(1);
  while(!s.empty() && (s.back() == ' ' || s.back() == '\t'))
    s.remove_suffix(1);
  if(!s.empty() && s.front() == '+')
    s.remove_prefix(1);
  int64_t i{};
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), i);
  if(ec != std::errc{} || p != s.data() + s.size())
    return std::nullopt;
  return i;
}

//! Text as a CSV field: a number, a missing value or text.
void classify(std::string_view s, Cell& c, Sheet& sheet)
{
  double v{};
  bool integral{};
  if(Dataset::parseNumber(s, v, integral))
  {
    c.kind = Kind::Number;
    c.number = v;
    c.integral = integral;
    c.wide = false;
    // Kept exact for the time column: a time in nanoseconds is past 2^53
    constexpr int64_t exactDouble = int64_t(1) << 53;
    if(integral)
      if(const auto i = exactInteger(s); i && (*i > exactDouble || *i < -exactDouble))
      {
        c.wide = true;
        c.text = uint32_t(sheet.integers.size());
        sheet.integers.push_back(*i);
      }
  }
  else if(Dataset::isMissingMarker(s))
  {
    c.kind = Kind::Missing;
  }
  else
  {
    c.kind = Kind::Text;
  }
}

//! The text of the element the reader is on, appended to `out`, as
//! readElementText gives it. Leaves the reader on the element's end.
void appendElementText(QXmlStreamReader& xml, QString& out)
{
  while(!xml.atEnd())
  {
    switch(xml.readNext())
    {
      case QXmlStreamReader::Characters:
      case QXmlStreamReader::EntityReference:
        out.append(xml.text());
        break;
      case QXmlStreamReader::StartElement:
        xml.raiseError(QObject::tr("Expected character data."));
        return;
      case QXmlStreamReader::EndElement:
        return;
      default:
        break;
    }
  }
}

//! The types of cell (attribute t).
enum class CellType
{
  Shared,    // "s": an index into the shared strings
  InlineStr, // "inlineStr": the text is in <is>
  Bool,      // "b"
  Error,     // "e": #N/A, #DIV/0!, ...: no value
  Text,      // "str": the text a formula gave; "d": an ISO 8601 date
  Number     // "n" or none
};

CellType cellType(QStringView t)
{
  if(t.isEmpty() || t == u"n")
    return CellType::Number;
  if(t == u"s")
    return CellType::Shared;
  if(t == u"inlineStr")
    return CellType::InlineStr;
  if(t == u"b")
    return CellType::Bool;
  if(t == u"e")
    return CellType::Error;
  return CellType::Text;
}

//! Reads a sheet's XML into a Sheet, with the shared strings it refers to.
struct SheetReader
{
  Sheet& sheet;
  //! The shared strings, each read once as a cell
  std::vector<Cell> shared;

  // Storage reused from cell to cell
  QString value;
  QString inlineText;
  std::string raw;

  //! The cell the reader is on (<c>), of type `type`, into `cell`, and its
  //! text into `raw`. Leaves the reader on the cell's end. False: the cell
  //! has no text at all.
  bool readCell(QXmlStreamReader& xml, CellType type, Cell& cell)
  {
    // resize(0), not clear(): clear() would give the memory back.
    value.resize(0);
    inlineText.resize(0);
    while(!xml.atEnd())
    {
      const auto tok = xml.readNext();
      if(tok == QXmlStreamReader::StartElement)
      {
        if(xml.name() == u"v")
        {
          value.resize(0);
          appendElementText(xml, value);
        }
        else if(xml.name() == u"is")
          inlineText = readRichText(xml);
        else
          xml.skipCurrentElement(); // <f> (the formula itself), <extLst>
      }
      else if(tok == QXmlStreamReader::EndElement && xml.name() == u"c")
        break;
    }

    cell.kind = Kind::Missing;
    cell.integral = false;
    cell.wide = false;
    cell.number = 0.;
    switch(type)
    {
      case CellType::Shared: {
        bool ok = false;
        const int index = QStringView{value}.trimmed().toInt(&ok);
        if(!ok || index < 0 || std::size_t(index) >= shared.size()
           || sheet.texts[index].empty())
          return false;
        const int col = cell.column;
        cell = shared[index];
        cell.column = col;
        raw = sheet.texts[index];
        return true;
      }
      case CellType::InlineStr:
        raw = inlineText.toStdString();
        break;
      default:
        raw = value.toStdString();
        break;
    }
    if(raw.empty())
      return false;

    switch(type)
    {
      case CellType::Bool:
        cell.kind = Kind::Bool;
        cell.number = QStringView{value}.trimmed() == u"1" ? 1. : 0.;
        break;
      case CellType::Error:
        break;
      default:
        classify(raw, cell, sheet);
        if(cell.kind == Kind::Text)
        {
          cell.text = uint32_t(sheet.texts.size());
          sheet.texts.push_back(raw);
        }
        break;
    }
    return true;
  }
};

//! A cell of the time column as nanoseconds in `unit`.
std::optional<int64_t>
cellTime(const Sheet& s, const Cell& c, Dataset::TimeFormat unit) noexcept
{
  switch(c.kind)
  {
    case Kind::Number:
      if(c.wide)
        return Dataset::toNanoseconds(s.integers[c.text], unit);
      if(c.integral && std::abs(c.number) < 9e18)
        return Dataset::toNanoseconds(int64_t(c.number), unit);
      return Dataset::toNanoseconds(c.number, unit);
    case Kind::Text:
      return Dataset::parseTime(s.texts[c.text], unit);
    default:
      return std::nullopt;
  }
}
}

std::vector<XLSXSheet> listXLSXSheets(const QString& file, QString& error)
{
  QString zipError;
  const QByteArray workbook = score::readZipMember(file, workbookPart, zipError);
  const QByteArray rels = workbook.isEmpty()
                              ? QByteArray{}
                              : score::readZipMember(file, workbookRelsPart, zipError);
  if(workbook.isEmpty() || rels.isEmpty())
  {
    error = QObject::tr("This is not an Excel workbook, or the file is damaged.");
    return {};
  }

  // Relationship id -> sheet part. Only worksheets: chart sheets have no cells.
  ossia::hash_map<QString, QString> targets;
  {
    QXmlStreamReader xml{rels};
    while(!xml.atEnd())
    {
      if(xml.readNext() == QXmlStreamReader::StartElement
         && xml.name() == u"Relationship")
      {
        const auto a = xml.attributes();
        if(a.value(QLatin1String("Type")).endsWith(u"/worksheet")
           && a.value(QLatin1String("TargetMode")) != u"External")
          targets.insert_or_assign(
              a.value(QLatin1String("Id")).toString(), resolveTarget(a.value(QLatin1String("Target")).toString()));
      }
    }
    if(xml.hasError())
    {
      error = QObject::tr("The workbook is damaged (%1).").arg(xml.errorString());
      return {};
    }
  }

  std::vector<XLSXSheet> sheets;
  QXmlStreamReader xml{workbook};
  while(!xml.atEnd())
  {
    if(xml.readNext() != QXmlStreamReader::StartElement || xml.name() != u"sheet")
      continue;
    const auto a = xml.attributes();
    if(!a.value(QLatin1String("state")).isEmpty() && a.value(QLatin1String("state")) != u"visible")
      continue; // "hidden", "veryHidden"

    // The id is r:id, in the relationships namespace; match it by local name.
    QString id;
    for(const auto& attr : a)
      if(attr.name() == u"id")
        id = attr.value().toString();

    auto it = targets.find(id);
    if(it == targets.end())
      continue;
    sheets.push_back({a.value(QLatin1String("name")).toString(), it->second});
  }
  if(xml.hasError())
  {
    error = QObject::tr("The workbook is damaged (%1).").arg(xml.errorString());
    return {};
  }
  if(sheets.empty())
    error = QObject::tr("The workbook has no visible worksheet.");
  return sheets;
}


namespace
{
//! The rows of `sheet` that `r` reads (skipped rows, header, at most
//! maxRows): the sheet's XML read whole, then made a table.
bool readSheet(
    const QString& file, const XLSXSheet& xsheet, const Dataset::Recipe& r,
    Dataset::Progress& progress, Sheet& sheet, QString& error)
{
  SheetReader reader{sheet, {}};
  {
    // Optional: a workbook with no text, or only inline text, has none.
    QString ignored;
    const QByteArray data = score::readZipMember(file, sharedStringsPart, ignored);
    if(!data.isEmpty())
    {
      const auto strings = readSharedStrings(data);
      sheet.texts.reserve(strings.size());
      reader.shared.reserve(strings.size());
      for(const auto& text : strings)
      {
        Cell c;
        c.text = uint32_t(sheet.texts.size());
        sheet.texts.push_back(text.toStdString());
        classify(sheet.texts.back(), c, sheet);
        reader.shared.push_back(c);
      }
    }
  }

  QString zipError;
  const QByteArray data = score::readZipMember(file, xsheet.member, zipError);
  if(data.isEmpty())
  {
    error = QObject::tr("Sheet %1 could not be read").arg(xsheet.name);
    return false;
  }

  // Rows as Excel numbers them, blank ones included: the sheet leaves most of
  // those out, the others hold no value
  const int skipRows = std::max(0, r.skipRows);
  int rowNumber = 0;
  bool header = r.header;
  bool any = false;
  int64_t seen = 0;
  const int64_t total = data.size();
  progress.set(0, total);

  std::vector<Cell> row;
  row.reserve(64);
  QXmlStreamReader xml{data};
  while(!xml.atEnd())
  {
    if(xml.readNext() != QXmlStreamReader::StartElement)
      continue;

    if(xml.name() == u"dimension")
    {
      // "A1:P48896": a hint for the room to reserve. It may be missing or
      // overstate the sheet, so it is not trusted past 2^24 cells.
      const auto attributes = xml.attributes();
      const QStringView ref = attributes.value(QLatin1String("ref"));
      const auto colon = ref.indexOf(u':');
      const QStringView last = colon < 0 ? ref : ref.mid(colon + 1);
      const int first = rowOfReference(colon < 0 ? ref : ref.left(colon));
      const int lastRow = rowOfReference(last);
      const int lastCol = columnOfReference(last);
      constexpr std::size_t maxHintCells = 1 << 24;
      if(first > 0 && lastRow >= first && lastCol >= 0)
      {
        std::size_t rows = std::size_t(lastRow - first + 1);
        if(r.maxRows >= 0)
          rows = std::min(rows, std::size_t(r.maxRows) + 1);
        // What the sheet says it spans, no more than the memory budget holds
        const auto hintCells = std::min<std::size_t>(
            maxHintCells, std::size_t(Dataset::detail::decodeLimit()) / sizeof(Cell));
        if(std::size_t(lastCol + 1) * rows <= hintCells)
        {
          sheet.rows.reserve(rows + 1);
          sheet.cells.reserve(std::size_t(lastCol + 1) * rows);
        }
      }
      continue;
    }
    if(xml.name() != u"row")
      continue;
    {
      // "r" numbers the row; without it, it follows the one before
      bool ok = false;
      const int n = xml.attributes().value(QLatin1String("r")).toInt(&ok);
      rowNumber = ok && n > rowNumber ? n : rowNumber + 1;
    }
    const bool skipped = rowNumber <= skipRows;

    if((++seen & 1023) == 0)
    {
      progress.set(xml.characterOffset(), total);
      if(progress.cancelled())
      {
        error = QObject::tr("Cancelled");
        return false;
      }
    }

    const bool isHeader = header && !skipped;
    if(isHeader)
      sheet.header.clear();
    row.clear();
    bool hasValue = false;
    int next = 0;
    int width = 0;
    while(!xml.atEnd())
    {
      const auto tok = xml.readNext();
      if(tok == QXmlStreamReader::StartElement && xml.name() == u"c")
      {
        Cell cell;
        CellType type;
        {
          // Not kept while the cell is read: the reader would then copy its
          // attributes at the next element.
          const auto attributes = xml.attributes();
          cell.column = columnOfReference(attributes.value(QLatin1String("r")));
          type = cellType(attributes.value(QLatin1String("t")));
        }
        if(cell.column < 0)
          cell.column = next;
        next = cell.column + 1;
        if(!reader.readCell(xml, type, cell))
          continue;
        hasValue = true;
        width = std::max(width, cell.column + 1);
        if(skipped)
          continue;
        if(isHeader)
        {
          if(std::ssize(sheet.header) <= cell.column)
            sheet.header.resize(cell.column + 1);
          sheet.header[cell.column] = reader.raw;
        }
        else if(cell.kind != Kind::Missing)
        {
          row.push_back(cell);
        }
      }
      else if(tok == QXmlStreamReader::EndElement && xml.name() == u"row")
        break;
    }

    // Empty rows are skipped, as CSV readers skip empty lines.
    if(!hasValue || skipped)
      continue;
    any = true;
    sheet.columns = std::max(sheet.columns, width);
    if(isHeader)
    {
      header = false;
      continue;
    }
    if(r.maxRows == 0)
      return true;
    sheet.cells.insert(sheet.cells.end(), row.begin(), row.end());
    sheet.rows.push_back(sheet.cells.size());
    if(r.maxRows >= 0 && sheet.rowCount() >= r.maxRows)
      return true;
  }
  if(xml.hasError())
  {
    error = QObject::tr("Sheet %1 is damaged (%2)").arg(xsheet.name, xml.errorString());
    return false;
  }
  if(!any)
  {
    error = QObject::tr("Sheet %1 has no cells").arg(xsheet.name);
    return false;
  }
  return true;
}

Dataset::TablePtr
buildTable(const Sheet& s, const Dataset::Recipe& recipe, QString& error)
{
  const int columns = s.columns;
  std::vector<std::string> names(columns), units(columns);
  for(int c = 0; c < columns; c++)
  {
    if(c < std::ssize(s.header))
      Dataset::splitNameAndUnit(s.header[c], names[c], units[c]);
    if(names[c].empty())
      names[c] = QObject::tr("Column %1").arg(columnName(c)).toStdString();
  }

  const int tc = recipe.timeColumn;
  if(tc >= columns)
  {
    error = QObject::tr("No time column %1").arg(tc);
    return {};
  }
  const auto cols = Dataset::detail::selectedColumns(recipe, columns);
  // A cell far from the others makes every column up to it, on every row
  constexpr int64_t maxCells = int64_t(1) << 28;
  if(s.rowCount() > 0 && std::ssize(cols) > maxCells / s.rowCount())
  {
    error = QObject::tr("%1 rows of %2 columns are too large a table: choose fewer columns")
                .arg(s.rowCount())
                .arg(cols.size());
    return {};
  }
  std::vector<int> slot(columns, -1);
  for(std::size_t k = 0; k < cols.size(); k++)
    slot[cols[k]] = int(k);

  Dataset::TableBuilder b{cols.size()};
  for(std::size_t k = 0; k < cols.size(); k++)
  {
    b.setName(k, names[cols[k]]);
    b.setUnit(k, units[cols[k]]);
  }
  b.setRate(recipe.rate > 0. ? recipe.rate : 1.);
  b.setOrder(recipe.order);
  b.reserve(s.rowCount());

  int64_t withoutTime = 0;
  for(int64_t r = 0; r < s.rowCount(); r++)
  {
    const std::span<const Cell> cells{s.cells.data() + s.rows[r], s.rows[r + 1] - s.rows[r]};
    if(tc >= 0)
    {
      std::optional<int64_t> t;
      for(const auto& c : cells)
        if(c.column == tc)
        {
          t = cellTime(s, c, Dataset::TimeFormat::of(recipe));
          break;
        }
      if(!t)
      {
        withoutTime++;
        continue;
      }
      b.time(*t);
    }

    // A cell that is not there is missing
    for(const auto& c : cells)
    {
      const int k = slot[c.column];
      if(k < 0)
        continue;
      switch(c.kind)
      {
        case Kind::Number:
          b.number(k, c.number, c.integral);
          break;
        case Kind::Bool:
          b.boolean(k, c.number != 0.);
          break;
        case Kind::Text:
          b.text(k, s.texts[c.text]);
          break;
        case Kind::Missing:
          break;
      }
    }
    b.endRow();
  }

  if(tc >= 0 && b.rows() == 0 && withoutTime > 0)
  {
    error = QObject::tr("No cell of column %1 is a time in the chosen unit")
                .arg(QString::fromStdString(names[tc]));
    return {};
  }
  return b.finalize();
}

//! The sheet named `name`, or the first one when it is empty.
const XLSXSheet* findSheet(
    const std::vector<XLSXSheet>& sheets, const QString& name, QString& error)
{
  if(name.isEmpty())
    return &sheets.front();
  for(const auto& s : sheets)
    if(s.name == name)
      return &s;
  error = QObject::tr("The workbook has no visible sheet %1").arg(name);
  return nullptr;
}

std::optional<Dataset::Probe>
probeSheet(const QString& path, const Dataset::Recipe* hint, QString& error)
{
  const auto sheets = listXLSXSheets(path, error);
  if(sheets.empty())
    return std::nullopt;
  const XLSXSheet* sheet = &sheets.front();
  if(hint && !hint->sheetOrDataset.isEmpty())
    if(auto s = findSheet(sheets, hint->sheetOrDataset, error))
      sheet = s;

  Dataset::Recipe r;
  r.format = QStringLiteral("xlsx");
  r.header = hint ? hint->header : true;
  r.skipRows = hint ? std::max(0, hint->skipRows) : 0;
  r.maxRows = 64;

  Sheet s;
  Dataset::Progress progress;
  if(!readSheet(path, *sheet, r, progress, s, error))
    return std::nullopt;
  auto t = buildTable(s, r, error);
  if(!t)
    return std::nullopt;

  auto p = Dataset::detail::probeFromTable(*t, r.format);
  p.suggested.header = r.header;
  p.suggested.skipRows = r.skipRows;
  p.suggested.sheetOrDataset = sheet->name;
  p.parts.reserve(sheets.size());
  for(const auto& sh : sheets)
    p.parts.push_back(sh.name);
  // Text in every column: the header may as well be data
  p.headerAmbiguous = r.header && t->rows > 0 && !t->columns.empty()
                      && std::all_of(t->columns.begin(), t->columns.end(), [](const auto& c) {
    return c.storage == Dataset::Storage::Generic;
  });
  return p;
}
}

QString XLSXReader::format() const noexcept
{
  return QStringLiteral("xlsx");
}

QSet<QString> XLSXReader::extensions() const noexcept
{
  return {QStringLiteral("xlsx"), QStringLiteral("xlsm")};
}

std::optional<Dataset::Probe>
XLSXReader::probe(const QString& path, QString& error) const
{
  try
  {
    return probeSheet(path, nullptr, error);
  }
  catch(...)
  {
    error = QObject::tr("The workbook could not be read");
  }
  return std::nullopt;
}

std::optional<Dataset::Probe>
XLSXReader::reprobe(const QString& path, const Dataset::Recipe& hint, QString& error) const
{
  try
  {
    return probeSheet(path, &hint, error);
  }
  catch(...)
  {
    error = QObject::tr("The workbook could not be read");
  }
  return std::nullopt;
}

Dataset::TablePtr XLSXReader::read(
    const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error) const
{
  try
  {
    const auto sheets = listXLSXSheets(path, error);
    if(sheets.empty())
      return {};
    const XLSXSheet* sheet = findSheet(sheets, recipe.sheetOrDataset, error);
    if(!sheet)
      return {};

    Sheet s;
    if(!readSheet(path, *sheet, recipe, progress, s, error))
      return {};
    auto t = buildTable(s, recipe, error);
    progress.set(progress.total.load(std::memory_order_relaxed),
                 progress.total.load(std::memory_order_relaxed));
    return t;
  }
  catch(const std::bad_alloc&)
  {
    error = QObject::tr("Not enough memory to read the workbook");
  }
  catch(...)
  {
    error = QObject::tr("The workbook could not be read");
  }
  return {};
}
}
