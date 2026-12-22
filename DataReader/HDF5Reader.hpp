#pragma once
#include <Dataset/Reader.hpp>

#include <QString>

#include <vector>

namespace DataReader
{
/**
 * @brief The datasets of an HDF5 file that can be read as a table: numbers
 * (integers or floats) in one or two dimensions, by path, group by group.
 *
 * Empty (and `error` set) when there is none or the file cannot be read.
 */
std::vector<QString> listHDF5Datasets(const QString& file, QString& error);

/**
 * @brief HDF5 files (.h5, .hdf5) as Datasets: one dataset, by path in
 * Recipe::sheetOrDataset (empty: the first one listHDF5Datasets gives).
 *
 * The probe lists every dataset with its rows, columns and type, and
 * suggests the one of the most values (the first by path among those): the
 * data, not the masks and metadata beside it.
 *
 * A dataset of one dimension is one column named after it; one of two
 * dimensions (rows, columns) gives a column per second index, "col0",
 * "col1", ... An integer time column, nanoseconds since the epoch for
 * instance, is read exactly.
 */
class HDF5Reader final : public Dataset::Reader
{
  SCORE_CONCRETE("a1c7e0f2-5b3d-4c86-9e4a-7d2f8b1c6e35")
public:
  QString format() const noexcept override;
  QSet<QString> extensions() const noexcept override;
  std::optional<Dataset::Probe> probe(const QString& path, QString& error) const override;
  std::optional<Dataset::Probe>
  reprobe(const QString& path, const Dataset::Recipe& hint, QString& error) const override;
  //! From every row, up to Dataset::detail::spanScanRows cells read.
  std::optional<int64_t>
  timeSpan(const QString& path, const Dataset::Recipe& recipe) const override;
  Dataset::TablePtr read(
      const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
      QString& error) const override;
  //! rows × columns × 4 bytes (+ 8 per row for the time), from the dimensions.
  int64_t
  memoryEstimate(const QString& path, const Dataset::Recipe& recipe) const override;
  bool canStream() const noexcept override { return true; }
  //! The shape and type of the datasets
  bool columnsFromMetadata() const noexcept override { return true; }
  //! The times read in one pass; a range of rows is then read from the
  //! blocks of rows that hold it, as hyperslabs.
  Dataset::StreamPtr openStream(
      const QString& path, const Dataset::Recipe& recipe, Dataset::Progress& progress,
      QString& error) const override;

  //! Rows of a block read when streaming; 0: about 64 Ki values.
  int64_t blockRows{};
};
}
