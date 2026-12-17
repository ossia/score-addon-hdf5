#include "DropCSV.hpp"

#include <DataReader/DropTable.hpp>

#include <ossia/detail/parse_strict.hpp>
#include <ossia/math/safe_math.hpp>

#include <algorithm>
#include <limits>

#include <AvndProcesses/DeviceRecorder.hpp>

namespace DataReader
{

void CSVDropHandler::dropPath(
    std::vector<ProcessDrop>& vec, const score::FilePath& filename,
    const score::DocumentContext& ctx) const noexcept
{
  QFile f{filename.absolute};
  auto res = f.open(QIODevice::ReadOnly);
  SCORE_ASSERT(res);
  auto data = (const char*)f.map(0, f.size());

  csv2::Reader<> r;
  r.parse_view({data, data + f.size()});

  int columns = r.cols();
  auto header = r.header();
  SCORE_ASSERT(columns >= 0);

  // rows() counts the line breaks: at least the number of data rows.
  std::size_t rows = r.rows();
  Table table;
  table.values.resize(boost::extents[columns][rows]);
  table.lengths.assign(columns, 0);

  for(const auto& addr : header)
  {
    std::string a;
    addr.read_raw_value(a);
    table.titles.push_back(a);
  }

  std::string v;
  for(const csv2::Reader<>::Row& row : r)
  {
    int track = 0;
    for(const auto& cell : row)
    {
      if(track >= columns)
        break;
      v.clear();
      cell.read_value(v);

      float res = 0.f;
      if(auto r = ossia::parse_strict<float>(v))
        res = *r;

      // Non-finite values stay out of the range, and out of the curve.
      if(!ossia::safe_isfinite(res))
        res = std::numeric_limits<float>::quiet_NaN();
      // A short row writes fewer columns: the next values of the others
      // follow without a gap.
      auto& length = table.lengths[track];
      if(length == rows)
      {
        rows = std::max<std::size_t>(rows * 2, 1);
        table.values.resize(boost::extents[columns][rows]);
      }
      table.values[track][length++] = res;
      track++;
    }
  }

  dropTable(vec, table);
}

QSet<QString> CSVDropHandler::fileExtensions() const noexcept
{
  return {"csv"};
}
}
