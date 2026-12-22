#include "XLSXReader.hpp"

#include <score/tools/Zip.hpp>

#include <ossia/detail/hash_map.hpp>
#include <ossia/math/safe_math.hpp>

#include <Dataset/Reader.hpp>
#include <Dataset/Readers/Columnar.hpp>

#include <QDir>
#include <QFileInfo>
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
//   xl/styles.xml               the number formats of the cell styles (optional)
//   xl/worksheets/sheetN.xml    <sheetData><row><c r="B2" s="1" t="..."><v>...</v></c>
// Elements are matched by local name: files from different writers use
// different namespace prefixes.
namespace DataReader
{
namespace
{
const QString workbookPart = QStringLiteral("xl/workbook.xml");
const QString workbookRelsPart = QStringLiteral("xl/_rels/workbook.xml.rels");
const QString sharedStringsPart = QStringLiteral("xl/sharedStrings.xml");
const QString stylesPart = QStringLiteral("xl/styles.xml");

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

//! @p damaged: the part ends before it should, or is not XML: the strings
//! read until then.
std::vector<QString> readSharedStrings(const QByteArray& data, bool& damaged)
{
  std::vector<QString> strings;
  QXmlStreamReader xml{data};
  while(!xml.atEnd())
  {
    if(xml.readNext() == QXmlStreamReader::StartElement && xml.name() == u"si")
      strings.push_back(readRichText(xml));
  }
  damaged = xml.hasError();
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
  Text,
  //! A number of a date format: nanoseconds since the Unix epoch
  Date
};

struct Cell
{
  int column{};
  Kind kind{Kind::Missing};
  bool integral{};
  //! An integer that a double does not hold exactly: in Sheet::integers
  bool wide{};
  double number{};
  //! Text: index in Sheet::texts. Wide integer, date: index in
  //! Sheet::integers. A date is a day, without time, when `integral`.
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
  //! Integers past 2^53, exact; dates in nanoseconds
  std::vector<int64_t> integers;
  //! What the workbook's XML, texts and cells take while it is read
  Dataset::detail::DecodeBudget budget;
  int columns{};

  //! The styles part could not be read whole, or numbers have a style it
  //! does not have: dates among them read as numbers.
  bool stylesDamaged{};
  //! The shared strings could not be read whole, or cells refer to one it
  //! does not have: their text is missing.
  bool textsDamaged{};

  int64_t rowCount() const noexcept { return int64_t(rows.size()) - 1; }
};

//! What the sheet could not read as the workbook has it, as the import
//! dialog and the inspector say it (Dataset::MalformedRecords::notes).
std::vector<std::string> notesOf(const Sheet& s)
{
  std::vector<std::string> notes;
  if(s.stylesDamaged)
    notes.push_back(
        QObject::tr("The workbook's styles could not be read: dates may show as numbers")
            .toStdString());
  if(s.textsDamaged)
    notes.push_back(
        QObject::tr("Part of the workbook's text could not be read: some text cells are empty")
            .toStdString());
  return notes;
}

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
        sheet.budget.charge(int64_t(sizeof(int64_t)));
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
  //! The number format of each cell style
  std::vector<XLSXNumberFormat> formats;
  bool date1904{};

  // Storage reused from cell to cell
  QString value;
  QString inlineText;
  std::string raw;

  //! A number of a cell of style `style` as its format shows it: a date,
  //! or seconds for a time of day or a duration.
  void applyFormat(Cell& cell, int style)
  {
    if(cell.kind != Kind::Number || style < 0)
      return;
    if(style >= std::ssize(formats))
    {
      // Not the default style: one the styles part should have
      if(style > 0)
        sheet.stylesDamaged = true;
      return;
    }
    switch(formats[style])
    {
      case XLSXNumberFormat::Number:
        break;
      case XLSXNumberFormat::Date:
      case XLSXNumberFormat::DateTime:
        // Out of the range of the times: the number, as it is stored
        if(const auto ns = excelSerialToNanoseconds(cell.number, date1904))
        {
          constexpr int64_t nsPerDay = 86'400'000'000'000;
          cell.kind = Kind::Date;
          cell.integral
              = formats[style] == XLSXNumberFormat::Date && *ns % nsPerDay == 0;
          cell.wide = false;
          cell.text = uint32_t(sheet.integers.size());
          sheet.budget.charge(int64_t(sizeof(int64_t)));
          sheet.integers.push_back(*ns);
        }
        break;
      case XLSXNumberFormat::Time:
        if(!cell.wide)
        {
          cell.number *= 86400.;
          cell.integral = false;
        }
        break;
    }
  }

  //! The cell the reader is on (<c>), of type `type` and style `style`, into
  //! `cell`, and its text into `raw`. Leaves the reader on the cell's end.
  //! False: the cell has no text at all.
  bool readCell(QXmlStreamReader& xml, CellType type, int style, Cell& cell)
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
        if(!ok || index < 0 || std::size_t(index) >= shared.size())
        {
          sheet.textsDamaged = true;
          return false;
        }
        if(sheet.texts[index].empty())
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
          sheet.budget.charge(int64_t(sizeof(std::string) + raw.size()));
          sheet.texts.push_back(raw);
        }
        else if(type == CellType::Number)
        {
          // Only a stored number has a number format: text that spells one
          // ("str" of a formula, inline text) stays what it says
          applyFormat(cell, style);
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
    case Kind::Date:
      // A date whatever the unit, as an ISO 8601 text cell is
      return s.integers[c.text];
    default:
      return std::nullopt;
  }
}
}

namespace
{
//! What the workbook part and its relationships say
struct Workbook
{
  std::vector<XLSXSheet> sheets;
  //! The styles part, if the workbook has one
  QString styles;
  //! Dates count from 1904-01-01, not 1899-12-30
  bool date1904{};
};

Workbook readWorkbook(const QString& file, QString& error)
{
  QString zipError;
  const QByteArray workbook = score::readZipMember(file, workbookPart, zipError);
  const QByteArray rels = workbook.isEmpty()
                              ? QByteArray{}
                              : score::readZipMember(file, workbookRelsPart, zipError);
  if(workbook.isEmpty() || rels.isEmpty())
  {
    error = QObject::tr("This is not an Excel workbook, or the file is damaged");
    return {};
  }

  Workbook wb;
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
        if(a.value(QLatin1String("TargetMode")) == u"External")
          continue;
        const auto type = a.value(QLatin1String("Type"));
        if(type.endsWith(u"/worksheet"))
          targets.insert_or_assign(
              a.value(QLatin1String("Id")).toString(), resolveTarget(a.value(QLatin1String("Target")).toString()));
        else if(type.endsWith(u"/styles"))
          wb.styles = resolveTarget(a.value(QLatin1String("Target")).toString());
      }
    }
    if(xml.hasError())
    {
      error = QObject::tr("The workbook is damaged (%1)").arg(xml.errorString());
      return {};
    }
  }

  auto& sheets = wb.sheets;
  QXmlStreamReader xml{workbook};
  while(!xml.atEnd())
  {
    if(xml.readNext() != QXmlStreamReader::StartElement)
      continue;
    if(xml.name() == u"workbookPr")
    {
      const auto v = xml.attributes().value(QLatin1String("date1904"));
      wb.date1904 = v == u"1" || v == u"true";
      continue;
    }
    if(xml.name() != u"sheet")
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
    error = QObject::tr("The workbook is damaged (%1)").arg(xml.errorString());
    return {};
  }
  if(sheets.empty())
    error = QObject::tr("The workbook has no visible worksheet");
  return wb;
}

XLSXNumberFormat builtinNumberFormat(int id) noexcept
{
  // ECMA-376 18.8.30: 14 m/d/yyyy, 15 d-mmm-yy, 16 d-mmm, 17 mmm-yy,
  // 18 h:mm AM/PM, 19 h:mm:ss AM/PM, 20 h:mm, 21 h:mm:ss, 22 m/d/yyyy h:mm,
  // 45 mm:ss, 46 [h]:mm:ss, 47 mmss.0
  if(id >= 14 && id <= 17)
    return XLSXNumberFormat::Date;
  if(id == 22)
    return XLSXNumberFormat::DateTime;
  if((id >= 18 && id <= 21) || (id >= 45 && id <= 47))
    return XLSXNumberFormat::Time;
  return XLSXNumberFormat::Number;
}

//! The number format of each cell style: <cellXfs> in order, each <xf>'s
//! numFmtId a built-in format or one of <numFmts>.
//! @p damaged: the part ends before it should, or is not XML.
std::vector<XLSXNumberFormat> readCellFormats(const QByteArray& data, bool& damaged)
{
  ossia::hash_map<int, XLSXNumberFormat> custom;
  std::vector<int> ids;
  QXmlStreamReader xml{data};
  // <numFmt> and <xf> are also in <dxfs> and <cellStyleXfs>: not cell styles
  bool inNumFmts = false;
  bool inCellXfs = false;
  while(!xml.atEnd())
  {
    switch(xml.readNext())
    {
      case QXmlStreamReader::StartElement: {
        const auto name = xml.name();
        if(name == u"numFmts")
          inNumFmts = true;
        else if(name == u"cellXfs")
          inCellXfs = true;
        else if(inNumFmts && name == u"numFmt")
        {
          const auto a = xml.attributes();
          bool ok = false;
          const int id = a.value(QLatin1String("numFmtId")).toInt(&ok);
          if(ok)
            custom.insert_or_assign(
                id, classifyXLSXNumberFormat(a.value(QLatin1String("formatCode"))));
        }
        else if(inCellXfs && name == u"xf")
        {
          bool ok = false;
          const int id = xml.attributes().value(QLatin1String("numFmtId")).toInt(&ok);
          ids.push_back(ok ? id : 0);
        }
        break;
      }
      case QXmlStreamReader::EndElement:
        if(xml.name() == u"numFmts")
          inNumFmts = false;
        else if(xml.name() == u"cellXfs")
          inCellXfs = false;
        break;
      default:
        break;
    }
  }
  // Damaged: the styles read until then
  damaged = xml.hasError();
  std::vector<XLSXNumberFormat> formats;
  formats.reserve(ids.size());
  for(int id : ids)
  {
    // A format of the workbook may take the id of a built-in one
    auto it = custom.find(id);
    formats.push_back(it != custom.end() ? it->second : builtinNumberFormat(id));
  }
  return formats;
}
}

std::vector<XLSXSheet> listXLSXSheets(const QString& file, QString& error)
{
  return readWorkbook(file, error).sheets;
}

XLSXNumberFormat classifyXLSXNumberFormat(QStringView code) noexcept
{
  bool date = false;
  bool time = false;
  bool month = false;
  const auto lower = [](QChar c) noexcept { return c.toLower().unicode(); };
  const qsizetype n = code.size();
  for(qsizetype i = 0; i < n; i++)
  {
    const char16_t c = lower(code[i]);
    switch(c)
    {
      case u';':
        // Only the first section, for positive numbers, as Excel shows dates
        i = n;
        break;
      case u'"': {
        const auto end = code.indexOf(u'"', i + 1);
        i = end < 0 ? n : end;
        break;
      }
      case u'\\':
      case u'_':
      case u'*':
        // An escaped character, a space as wide as one, a fill character
        i++;
        break;
      case u'[': {
        const auto end = code.indexOf(u']', i + 1);
        if(end < 0)
        {
          i = n;
          break;
        }
        // [h], [mm], [ss]: elapsed time. Others: colors, locales, conditions
        const QStringView inner = code.sliced(i + 1, end - i - 1);
        if(!inner.isEmpty())
        {
          const char16_t first = lower(inner[0]);
          if((first == u'h' || first == u'm' || first == u's')
             && std::all_of(inner.begin(), inner.end(), [&](QChar x) {
            return lower(x) == first;
          }))
            time = true;
        }
        i = end;
        break;
      }
      case u'y':
      case u'd':
        date = true;
        break;
      case u'h':
      case u's':
        time = true;
        break;
      case u'm':
        month = true;
        break;
      case u'a':
        if(code.sliced(i).startsWith(u"am/pm", Qt::CaseInsensitive))
        {
          time = true;
          i += 4;
        }
        else if(code.sliced(i).startsWith(u"a/p", Qt::CaseInsensitive))
        {
          time = true;
          i += 2;
        }
        break;
      default:
        break;
    }
  }
  // m is minutes next to hours or seconds, a month otherwise
  date = date || (month && !time);
  if(date)
    return time ? XLSXNumberFormat::DateTime : XLSXNumberFormat::Date;
  return time ? XLSXNumberFormat::Time : XLSXNumberFormat::Number;
}

std::optional<int64_t> excelSerialToNanoseconds(double serial, bool date1904) noexcept
{
  // Past a few hundred thousand days the nanoseconds overflow anyway: no
  // conversion of a huge double to an integer
  if(!ossia::safe_isfinite(serial) || serial > 1e7 || serial < -1e7)
    return std::nullopt;
  const double day = std::floor(serial);
  // Excel shows times to the millisecond: 0.1 s is not 0.0999999 s
  const int64_t ms = std::llround((serial - day) * 86'400'000.);
  int64_t days = int64_t(day);
  // 1900-01-01 is serial 1, but serial 60 is 1900-02-29, which did not exist:
  // serials before it are a day later than counted from 1899-12-30
  if(!date1904 && serial > 0. && serial < 60.)
    days++;
  // The epochs in days from 1970-01-01: 1899-12-30, 1904-01-01
  days += date1904 ? -24'107 : -25'569;
  int64_t msTotal{}, ns{};
  if(Dataset::detail::mul_overflow(days, 86'400'000, &msTotal)
     || Dataset::detail::add_overflow(msTotal, ms, &msTotal)
     || Dataset::detail::mul_overflow(msTotal, 1'000'000, &ns))
    return std::nullopt;
  return ns;
}


namespace
{
//! The rows of `sheet` that `r` reads (skipped rows, header, at most
//! maxRows): the sheet's XML read whole, then made a table.
bool readSheet(
    const QString& file, const Workbook& wb, const XLSXSheet& xsheet,
    const Dataset::Recipe& r, Dataset::Progress& progress, Sheet& sheet, QString& error)
{
  SheetReader reader{sheet, {}, {}, wb.date1904};
  {
    // Optional too: without styles, every number is a number. One the
    // workbook names and that cannot be read is damaged.
    QString ignored;
    const QByteArray data = score::readZipMember(
        file, wb.styles.isEmpty() ? stylesPart : wb.styles, ignored);
    if(!data.isEmpty())
      reader.formats = readCellFormats(data, sheet.stylesDamaged);
    else if(!wb.styles.isEmpty())
      sheet.stylesDamaged = true;
  }
  {
    // Optional: a workbook with no text, or only inline text, has none.
    QString ignored;
    const QByteArray data = score::readZipMember(file, sharedStringsPart, ignored);
    if(!data.isEmpty())
    {
      if(!sheet.budget.charge(data.size()))
      {
        error = Dataset::budgetError(sheet.budget);
        return false;
      }
      const auto strings = readSharedStrings(data, sheet.textsDamaged);
      // The texts as read, then as kept with a cell each
      int64_t bytes
          = int64_t(strings.size())
            * int64_t(sizeof(QString) + sizeof(std::string) + 2 * sizeof(Cell));
      for(const auto& text : strings)
        bytes += 3 * int64_t(text.size());
      if(!sheet.budget.charge(bytes))
      {
        error = Dataset::budgetError(sheet.budget);
        return false;
      }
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
    // What is wrong, not where the file is: the drop handler names it
    zipError.replace(file, QObject::tr("the workbook"));
    error = zipError.isEmpty()
                ? QObject::tr("Sheet %1 could not be read").arg(xsheet.name)
                : QObject::tr("Sheet %1 could not be read: %2").arg(xsheet.name, zipError);
    return false;
  }
  if(!sheet.budget.charge(data.size()))
  {
    error = Dataset::budgetError(sheet.budget);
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
        const int64_t bytes = int64_t(
            std::size_t(lastCol + 1) * rows * sizeof(Cell)
            + (rows + 1) * sizeof(std::size_t));
        if(std::size_t(lastCol + 1) * rows <= hintCells && bytes <= sheet.budget.room())
        {
          sheet.budget.charge(bytes);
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
        int style = 0;
        {
          // Not kept while the cell is read: the reader would then copy its
          // attributes at the next element.
          const auto attributes = xml.attributes();
          cell.column = columnOfReference(attributes.value(QLatin1String("r")));
          type = cellType(attributes.value(QLatin1String("t")));
          bool ok = false;
          style = attributes.value(QLatin1String("s")).toInt(&ok);
          if(!ok)
            style = 0;
        }
        if(cell.column < 0)
          cell.column = next;
        next = cell.column + 1;
        if(!reader.readCell(xml, type, style, cell))
          continue;
        hasValue = true;
        width = std::max(width, cell.column + 1);
        if(skipped)
          continue;
        if(isHeader)
        {
          if(std::ssize(sheet.header) <= cell.column)
            sheet.header.resize(cell.column + 1);
          sheet.header[cell.column]
              = cell.kind == Kind::Date
                    ? Dataset::detail::formatIso8601(sheet.integers[cell.text], cell.integral)
                    : reader.raw;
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
    // Charged before the cells grow, as they would grow
    if(const std::size_t needed = sheet.cells.size() + row.size();
       needed > sheet.cells.capacity())
    {
      const std::size_t room = std::max(needed, 2 * sheet.cells.capacity());
      if(!sheet.budget.charge(int64_t((room - sheet.cells.capacity()) * sizeof(Cell))))
      {
        error = Dataset::budgetError(sheet.budget);
        return false;
      }
      sheet.cells.reserve(room);
    }
    if(sheet.rows.size() == sheet.rows.capacity()
       && !sheet.budget.charge(int64_t(sheet.rows.capacity() * sizeof(std::size_t))))
    {
      error = Dataset::budgetError(sheet.budget);
      return false;
    }
    // Texts and integers of the row, charged as they were read
    if(sheet.budget.exceeded())
    {
      error = Dataset::budgetError(sheet.budget);
      return false;
    }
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
        case Kind::Date:
          // As the columnar readers give their dates
          b.text(k, Dataset::detail::formatIso8601(s.integers[c.text], c.integral));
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
  auto t = b.finalize();
  if(!t)
  {
    error = Dataset::budgetError(b.budget());
    return {};
  }
  t->malformed.notes = notesOf(s);
  return t;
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
  const auto wb = readWorkbook(path, error);
  const auto& sheets = wb.sheets;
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
  if(!readSheet(path, wb, *sheet, r, progress, s, error))
    return std::nullopt;
  auto t = buildTable(s, r, error);
  if(!t)
    return std::nullopt;

  auto p = Dataset::detail::probeFromTable(*t, r.format);
  p.malformed = t->malformed;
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

std::optional<int64_t>
XLSXReader::timeSpan(const QString& path, const Dataset::Recipe& recipe) const
{
  if(recipe.timeColumn < 0 || QFileInfo{path}.size() > spanFileLimit)
    return std::nullopt;
  // The time column alone: no other column kept. Sorted: as stored, a time
  // that goes back would take the time before it, not be an extreme.
  Dataset::Recipe r = recipe;
  r.columns = {recipe.timeColumn};
  r.order = Dataset::RowOrder::Sorted;
  constexpr int64_t cap = Dataset::detail::spanScanRows;
  r.maxRows = r.maxRows >= 0 ? std::min(r.maxRows, cap + 1) : cap + 1;
  Dataset::Progress progress;
  QString error;
  const auto t = read(path, r, progress, error);
  if(!t || t->time.empty() || t->rows > cap)
    return std::nullopt;
  return Dataset::detail::spanBetween(t->time[0], t->time[t->time.size() - 1]);
}

Dataset::TablePtr XLSXReader::read(
    const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
    QString& error) const
{
  try
  {
    const auto wb = readWorkbook(path, error);
    if(wb.sheets.empty())
      return {};
    const XLSXSheet* sheet = findSheet(wb.sheets, recipe.sheetOrDataset, error);
    if(!sheet)
      return {};

    Sheet s;
    if(!readSheet(path, wb, *sheet, recipe, progress, s, error))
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
