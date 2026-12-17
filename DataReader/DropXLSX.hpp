#pragma once
#include <Process/Drop/ProcessDropHandler.hpp>

namespace DataReader
{
//! Dropping an Excel workbook: one sheet, read like a CSV file.
class XLSXDropHandler final : public Process::ProcessDropHandler
{
  SCORE_CONCRETE("ee007ca0-74e4-4d4d-b209-5b89e30548cf")

  QSet<QString> fileExtensions() const noexcept override;

  void dropPath(
      std::vector<ProcessDrop>& vec, const score::FilePath& filename,
      const score::DocumentContext& ctx) const noexcept override;
};
}
