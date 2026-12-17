#include "DropXLSX.hpp"

#include <DataReader/DropTable.hpp>
#include <DataReader/XLSXReader.hpp>

#include <QApplication>
#include <QDebug>
#include <QFileInfo>
#include <QInputDialog>
#include <QMessageBox>
#include <QStringList>

namespace DataReader
{
namespace
{
bool hasGui()
{
  return qobject_cast<QApplication*>(qApp) != nullptr;
}

void reportError(const QString& file, const QString& error)
{
  qWarning() << "Excel import:" << error;
  if(hasGui())
    QMessageBox::warning(
        nullptr, QObject::tr("Excel import"),
        QObject::tr("Could not import %1.\n\n%2").arg(QFileInfo{file}.fileName(), error));
}
}

void XLSXDropHandler::dropPath(
    std::vector<ProcessDrop>& vec, const score::FilePath& filename,
    const score::DocumentContext& ctx) const noexcept
{
  const QString& file = filename.absolute;
  QString error;

  const auto sheets = listXLSXSheets(file, error);
  if(sheets.empty())
  {
    reportError(file, error);
    return;
  }

  // Several sheets: ask which one. Without a window to ask in, the first.
  std::size_t chosen = 0;
  if(sheets.size() > 1 && hasGui())
  {
    QStringList names;
    for(const auto& s : sheets)
      names.push_back(s.name);

    bool ok = false;
    const QString item = QInputDialog::getItem(
        nullptr, QObject::tr("Excel import"),
        QObject::tr("%1 has %2 sheets. Which one to import?")
            .arg(QFileInfo{file}.fileName())
            .arg(sheets.size()),
        names, 0, false, &ok);
    if(!ok)
      return; // cancelled: nothing is dropped
    chosen = std::max<qsizetype>(0, names.indexOf(item));
  }

  auto table = readXLSXSheet(file, sheets[chosen], error);
  if(!table)
  {
    reportError(file, error);
    return;
  }

  dropTable(vec, *table);
}

QSet<QString> XLSXDropHandler::fileExtensions() const noexcept
{
  return {"xlsx", "xlsm"};
}
}
