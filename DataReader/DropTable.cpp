#include "DropTable.hpp"

#include <Curve/Commands/UpdateCurve.hpp>
#include <Curve/Segment/PointArray/PointArraySegment.hpp>

#include <Automation/AutomationModel.hpp>
#include <Automation/Commands/SetAutomationMax.hpp>

#include <ossia/math/safe_math.hpp>

#include <algorithm>
#include <limits>
#include <span>

namespace DataReader
{

void dropTable(std::vector<Process::ProcessDropHandler::ProcessDrop>& vec, Table& table)
{
  auto for_each
      = [&vec](std::string_view path, auto&& generated_data, float min, float max) {
    Process::ProcessDropHandler::ProcessDrop p;
    p.creation.prettyName = QString::fromUtf8(path);

    p.creation.key = Metadata<ConcreteKey_k, Automation::ProcessModel>::get();
    p.setup = [min, max, data = std::move(generated_data)](
                  Process::ProcessModel& proc, score::Dispatcher& disp) mutable {
      auto& p = safe_cast<Automation::ProcessModel&>(proc);

      disp.submit(new Automation::SetMin(p, min));
      disp.submit(new Automation::SetMax(p, max));
      disp.submit(new Curve::UpdateCurve(p.curve(), std::move(data)));
    };
    vec.push_back(p);
  };

  const std::size_t columns = table.lengths.size();
  for(std::size_t i = 0; i < columns; i++)
  {
    const std::span<float> column{table.values[i].origin(), table.lengths[i]};

    // Non-finite values stay out of the range, and out of the curve.
    float min = std::numeric_limits<float>::max();
    float max = std::numeric_limits<float>::lowest();
    for(float v : column)
    {
      if(ossia::safe_isfinite(v))
      {
        min = std::min(min, v);
        max = std::max(max, v);
      }
    }

    if(max - min > 0.00000000000001f)
      for(float& f : column)
        f = (f - min) / (max - min);

    // A header shorter than the data leaves the column without a title.
    std::string_view title = i < table.titles.size() ? table.titles[i] : std::string_view{};
    for_each(title, Curve::curveFromSamples(column), min, max);
  }
}
}
