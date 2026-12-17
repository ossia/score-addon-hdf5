#include "XLSXReader.hpp"

#include <score/tools/Zip.hpp>

#include <ossia/detail/hash_map.hpp>
#include <ossia/detail/parse_strict.hpp>
#include <ossia/math/safe_math.hpp>

#include <QDir>
#include <QObject>
#include <QXmlStreamReader>

#include <algorithm>
#include <limits>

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

//! The same reading as a CSV cell: a number, else 0; non-finite is NaN.
float cellValue(QStringView text)
{
  float res = 0.f;
  // ASCII text short enough for a number is parsed from the stack.
  char ascii[64];
  bool isAscii = text.size() <= qsizetype(sizeof(ascii));
  for(qsizetype i = 0; isAscii && i < text.size(); i++)
  {
    const char16_t u = text[i].unicode();
    isAscii = u < 0x80;
    ascii[i] = char(u);
  }
  if(isAscii)
  {
    if(auto r = ossia::parse_strict<float>({ascii, std::size_t(text.size())}))
      res = *r;
  }
  else
  {
    const QByteArray utf8 = text.toUtf8();
    if(auto r = ossia::parse_strict<float>({utf8.constData(), std::size_t(utf8.size())}))
      res = *r;
  }
  if(!ossia::safe_isfinite(res))
    res = std::numeric_limits<float>::quiet_NaN();
  return res;
}

//! The shared strings, and the value each has as a cell.
struct SharedStrings
{
  std::vector<QString> text;
  std::vector<float> values;
};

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

//! The types of cell (attribute t) that are not read as their <v>.
enum class CellType
{
  Shared,    // "s": an index into the shared strings
  InlineStr, // "inlineStr": the text is in <is>
  Bool,      // "b"
  Value,     // "n" or none: a number. "str": the text a formula gave. "e": an
             // error such as #N/A, which is not a number. "d": an ISO 8601 date.
};

CellType cellType(QStringView t)
{
  if(t == u"s")
    return CellType::Shared;
  if(t == u"inlineStr")
    return CellType::InlineStr;
  if(t == u"b")
    return CellType::Bool;
  return CellType::Value;
}

//! A cell as a CSV field: empty, or its value and the text it holds.
struct CellRead
{
  bool empty = true;
  float value = 0.f;
  QStringView text;
};

//! The cell the reader is on (<c>), of type `type`. Leaves the reader on the
//! cell's end. `value` and `inlineText` are storage reused from cell to cell;
//! the text returned may point into them.
CellRead readCell(
    QXmlStreamReader& xml, CellType type, const SharedStrings& shared, QString& value,
    QString& inlineText)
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

  switch(type)
  {
    case CellType::Shared:
    {
      bool ok = false;
      const int index = QStringView{value}.trimmed().toInt(&ok);
      if(ok && index >= 0 && std::size_t(index) < shared.text.size()
         && !shared.text[index].isEmpty())
        return {false, shared.values[index], shared.text[index]};
      return {};
    }
    case CellType::InlineStr:
      if(inlineText.isEmpty())
        return {};
      return {false, cellValue(inlineText), inlineText};
    case CellType::Bool:
    {
      const bool one = QStringView{value}.trimmed() == u"1";
      return {false, one ? 1.f : 0.f, one ? QStringView{u"1"} : QStringView{u"0"}};
    }
    case CellType::Value:
      break;
  }
  if(value.isEmpty())
    return {};
  return {false, cellValue(value), value};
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

std::optional<Table>
readXLSXSheet(const QString& file, const XLSXSheet& sheet, QString& error)
{
  // Every path returns `res`, so that it is built in place: multi_array has
  // no move constructor, and a move would copy the whole table.
  std::optional<Table> res;

  SharedStrings shared;
  {
    // Optional: a workbook with no text, or only inline text, has none.
    QString ignored;
    const QByteArray data = score::readZipMember(file, sharedStringsPart, ignored);
    if(!data.isEmpty())
      shared.text = readSharedStrings(data);
    shared.values.reserve(shared.text.size());
    for(const auto& text : shared.text)
      shared.values.push_back(cellValue(text));
  }

  QString zipError;
  const QByteArray data = score::readZipMember(file, sheet.member, zipError);
  if(data.isEmpty())
  {
    error = QObject::tr("Sheet %1 could not be read.").arg(sheet.name);
    return res;
  }

  Table& table = res.emplace();
  auto& values = table.values;
  // The first row with a value is the header; the rows after it are data.
  bool header = false;
  bool sized = false;
  std::size_t rows = 0;
  std::size_t columns = 0;

  // Room for `col` and, for data, the current row: more rows double the room.
  auto makeRoom = [&](std::size_t col, std::size_t row) {
    const std::size_t haveCols = values.shape()[0];
    const std::size_t haveRows = values.shape()[1];
    if(col < haveCols && row < haveRows)
      return;
    values.resize(boost::extents[std::max(haveCols, col + 1)]
                                [row < haveRows ? haveRows : std::max(haveRows * 2, row + 1)]);
  };

  QString value;
  QString inlineText;
  QXmlStreamReader xml{data};
  while(!xml.atEnd())
  {
    if(xml.readNext() != QXmlStreamReader::StartElement)
      continue;

    if(xml.name() == u"dimension" && !sized)
    {
      // "A1:P48896": a hint for the initial size. It may be missing or
      // overstate the sheet, so it is not trusted past 2^24 cells.
      const auto attributes = xml.attributes();
      const QStringView ref = attributes.value(QLatin1String("ref"));
      const auto colon = ref.indexOf(u':');
      const QStringView last = colon < 0 ? ref : ref.mid(colon + 1);
      const int first = rowOfReference(colon < 0 ? ref : ref.left(colon));
      const int lastRow = rowOfReference(last);
      const int lastCol = columnOfReference(last);
      constexpr std::size_t maxHintCells = 1 << 24;
      if(first > 0 && lastRow >= first && lastCol >= 0
         && std::size_t(lastCol + 1) * std::size_t(lastRow - first + 1) <= maxHintCells)
        values.resize(boost::extents[lastCol + 1][std::max(lastRow - first, 1)]);
      continue;
    }
    if(xml.name() != u"row")
      continue;

    if(!sized)
    {
      if(values.shape()[1] == 0)
        values.resize(boost::extents[0][1024]);
      sized = true;
    }

    bool rowHasValue = false;
    int next = 0;
    while(!xml.atEnd())
    {
      const auto tok = xml.readNext();
      if(tok == QXmlStreamReader::StartElement && xml.name() == u"c")
      {
        int col;
        CellType type;
        {
          // Not kept while the cell is read: the reader would then copy its
          // attributes at the next element.
          const auto attributes = xml.attributes();
          col = columnOfReference(attributes.value(QLatin1String("r")));
          type = cellType(attributes.value(QLatin1String("t")));
        }
        if(col < 0)
          col = next;
        const CellRead cell = readCell(xml, type, shared, value, inlineText);
        next = col + 1;
        if(cell.empty)
          continue;
        rowHasValue = true;
        columns = std::max(columns, std::size_t(col) + 1);
        if(!header)
        {
          makeRoom(col, 0);
          if(table.titles.size() <= std::size_t(col))
            table.titles.resize(col + 1);
          table.titles[col] = cell.text.trimmed().toString().toStdString();
        }
        else
        {
          makeRoom(col, rows);
          values[col][rows] = cell.value;
        }
      }
      else if(tok == QXmlStreamReader::EndElement && xml.name() == u"row")
        break;
    }
    // Empty rows are skipped, as CSV readers skip empty lines.
    if(rowHasValue)
    {
      if(header)
        rows++;
      header = true;
    }
  }
  if(xml.hasError())
  {
    error = QObject::tr("Sheet %1 is damaged (%2).").arg(sheet.name, xml.errorString());
    res.reset();
    return res;
  }
  if(!header)
  {
    error = QObject::tr("Sheet %1 has no cells.").arg(sheet.name);
    res.reset();
    return res;
  }

  // Columns are the widest row's, header included. A missing cell was never
  // written: it keeps the 0 the storage starts with, as an empty CSV field.
  table.titles.resize(columns);
  for(std::size_t c = 0; c < columns; c++)
    if(table.titles[c].empty())
      table.titles[c] = QObject::tr("Column %1").arg(columnName(int(c))).toStdString();
  table.lengths.assign(columns, rows);
  return res;
}
}
