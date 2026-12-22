// A data file dropped on the timeline with this add-on loaded as a plug-in,
// through score's own drop handlers: a .csv, an .xlsx or an .h5 each gives one
// Dataset that reads the file, and nothing next to it.

#include "XLSXTestWorkbook.hpp"

#include <Process/Drop/ProcessDropHandler.hpp>
#include <Process/Process.hpp>

#include <Scenario/Commands/CommandAPI.hpp>
#include <Scenario/Commands/Interval/AddProcessToInterval.hpp>
#include <Scenario/Document/Interval/IntervalModel.hpp>
#include <Scenario/Process/ScenarioModel.hpp>

#include <score/application/GUIApplicationContext.hpp>

#include <core/document/Document.hpp>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QAbstractItemView>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <Dataset/ImportDialog.hpp>
#include <Dataset/Model.hpp>
#include <Dataset/Settings/Model.hpp>
#include <Dataset/SettingsTabs.hpp>
#include <catch2/catch_test_macros.hpp>
#include <highfive/highfive.hpp>
#include <score_test/App.hpp>
#include <score_test/Document.hpp>
#include <score_test/Project.hpp>

#include <functional>
#include <string>
#include <vector>

using namespace xlsx_test;

namespace
{
template <typename F>
bool waitFor(F&& pred, int ms = 10000)
{
  QElapsedTimer timer;
  timer.start();
  while(!pred() && timer.elapsed() < ms)
  {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QThread::msleep(1);
  }
  return pred();
}

Scenario::ProcessModel* mainScenario(score::Document& doc)
{
  for(auto& p : score::test::base_interval(doc).processes)
    if(auto s = qobject_cast<Scenario::ProcessModel*>(&p))
      return s;
  return nullptr;
}

struct Dropped
{
  //! The drops of every handler that took the file
  int drops{};
  //! The Dataset among them, set up as its drop says
  Dataset::ProcessModel* dataset{};
};

//! `file` dropped in an empty spot of the main scenario: each drop's process
//! in a new box, set up as the drop says.
Dropped drop(score::Document& doc, const QString& file)
{
  auto* scenario = mainScenario(doc);
  REQUIRE(scenario);

  QMimeData mime;
  mime.setUrls({QUrl::fromLocalFile(file)});
  const auto& handlers = doc.context().app.interfaces<Process::ProcessDropHandlerList>();
  auto drops = handlers.getDrop(mime, doc.context());

  Dropped res;
  res.drops = int(drops.size());
  if(drops.empty())
    return res;

  Scenario::Command::Macro m{new Scenario::Command::AddProcessInNewBoxMacro, doc.context()};
  for(auto& d : drops)
  {
    auto& box = m.createBox(
        *scenario, TimeVal::fromMsecs(1000), TimeVal::fromMsecs(2000), 0.1);
    auto* p = m.createProcessInNewSlot(box, d.creation);
    REQUIRE(p);
    score::Dispatcher_T disp{m};
    if(d.setup)
      d.setup(*p, disp);
    if(auto* ds = qobject_cast<Dataset::ProcessModel*>(p))
      res.dataset = ds;
  }
  m.commit();
  return res;
}

//! The table of the Dataset `res` dropped, once read
Dataset::TablePtr table(const Dropped& res)
{
  REQUIRE(res.dataset);
  auto& p = *res.dataset;
  REQUIRE(waitFor([&] {
    return p.status() == Dataset::ProcessModel::Status::Ready && p.table();
  }));
  return p.table();
}

//! Calls `answer` with the next modal dialog once it is open, from inside its
//! event loop; `asked` says whether one opened. The answer runs inside the drop
//! handler, which is noexcept: it must not throw, so no REQUIRE in it.
struct DialogAnswer
{
  QTimer timer;
  bool asked = false;

  explicit DialogAnswer(std::function<void(QWidget&)> answer)
  {
    timer.setInterval(10);
    QObject::connect(&timer, &QTimer::timeout, [this, answer = std::move(answer)] {
      if(auto* w = QApplication::activeModalWidget())
      {
        // The import dialog opens while it reads the file: answered once it
        // shows it, or says why it cannot
        if(auto* d = qobject_cast<Dataset::ImportDialog*>(w);
           d && !d->ready() && d->readError().isEmpty())
          return;
        timer.stop();
        asked = true;
        answer(*w);
      }
    });
    timer.start();
  }
};

//! `w` as a T, or nothing after closing it: a dialog nobody answers would
//! leave the test waiting in its event loop
template <typename T>
T* expectDialog(QWidget& w)
{
  auto* d = qobject_cast<T*>(&w);
  CHECK(d);
  if(!d)
    w.close();
  return d;
}

QStringList items(const QComboBox& c)
{
  QStringList res;
  for(int i = 0; i < c.count(); i++)
    res.push_back(c.itemText(i));
  return res;
}

//! Drops without the import dialog, unless the file leaves a choice
void noImportDialog(const score::GUIApplicationContext& ctx)
{
  auto& s = ctx.settings<Dataset::Settings::Model>();
  s.setShowImportDialog(false);
  s.setDropStorage(Dataset::Settings::DropStorages{}.reference);
}

std::vector<std::string> names(const Dataset::Table& t)
{
  std::vector<std::string> res;
  for(const auto& c : t.columns)
    res.push_back(c.name);
  return res;
}

std::vector<ossia::value> values(const Dataset::Table& t, std::size_t col)
{
  std::vector<ossia::value> res;
  for(int64_t r = 0; r < t.rows; r++)
    res.push_back(t.value(col, r));
  return res;
}

// Columns: increasing, increasing from 10, a non-finite value, text.
const QByteArray tableRows = R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>a</t></is></c><c r="B1" t="inlineStr"><is><t>b</t></is></c><c r="C1" t="inlineStr"><is><t>gap</t></is></c><c r="D1" t="inlineStr"><is><t>label</t></is></c></row>
<row r="2"><c r="A2"><v>0</v></c><c r="B2"><v>10</v></c><c r="C2"><v>1</v></c><c r="D2" t="inlineStr"><is><t>x</t></is></c></row>
<row r="3"><c r="A3"><v>5</v></c><c r="B3"><v>20</v></c><c r="C3"><v>inf</v></c><c r="D3" t="inlineStr"><is><t>y</t></is></c></row>
<row r="4"><c r="A4"><v>10</v></c><c r="B4"><v>30</v></c><c r="C4"><v>3</v></c><c r="D4" t="inlineStr"><is><t>z</t></is></c></row>)";

const QByteArray tableCSV = "a,b,gap,label\n0,10,1,x\n5,20,inf,y\n10,30,3,z\n";

void checkTable(const Dataset::Table& t)
{
  CHECK(names(t) == std::vector<std::string>{"a", "b", "gap", "label"});
  REQUIRE(t.rows == 3);
  CHECK(values(t, 0) == std::vector<ossia::value>{0, 5, 10});
  CHECK(values(t, 1) == std::vector<ossia::value>{10, 20, 30});
  CHECK(t.columns[2].nonFinite == 1);
  CHECK(t.columns[2].min == 1.f);
  CHECK(t.columns[2].max == 3.f);
  CHECK(
      values(t, 3)
      == std::vector<ossia::value>{std::string("x"), std::string("y"), std::string("z")});
}

//! Writes an HDF5 file with `fill`
template <typename F>
QString h5(Folder& folder, const QString& name, F&& fill)
{
  const QString path = folder.dir.filePath(name);
  HighFive::File f{path.toStdString(), HighFive::File::Truncate};
  fill(f);
  return path;
}

const std::vector<std::vector<float>> matrix{
    {0.f, 10.f, 100.f}, {1.f, 11.f, 101.f}, {2.f, 12.f, 102.f}, {3.f, 13.f, 103.f}};

void checkMatrix(const Dataset::Table& t)
{
  CHECK(names(t) == std::vector<std::string>{"col0", "col1", "col2"});
  REQUIRE(t.rows == 4);
  for(int c = 0; c < 3; c++)
    for(int r = 0; r < 4; r++)
      CHECK(t.numeric(c, r)[0] == matrix[r][c]);
}
}

TEST_CASE("a .csv drops as one Dataset, and no automation", "[addons][csv][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;

    const auto res = drop(*doc, folder.file("table.csv", tableCSV));
    CHECK(res.drops == 1);
    REQUIRE(res.dataset);
    CHECK(res.dataset->recipe().format == "csv");
    checkTable(*table(res));
  });
}

TEST_CASE("an .xlsx drops as a Dataset, the same as its .csv", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;

    const auto xlsx = drop(*doc, folder.oneSheet("table.xlsx", tableRows));
    CHECK(xlsx.drops == 1);
    REQUIRE(xlsx.dataset);
    CHECK(xlsx.dataset->recipe().format == "xlsx");
    CHECK(xlsx.dataset->recipe().sheetOrDataset == "Data");
    const auto fromXLSX = table(xlsx);
    checkTable(*fromXLSX);

    const auto csv = drop(*doc, folder.file("table.csv", tableCSV));
    CHECK(Dataset::sameContents(*fromXLSX, *table(csv)));

    // .xlsm is the same format with macros, which are not read.
    const auto xlsm = drop(*doc, folder.oneSheet("table.xlsm", tableRows));
    CHECK(xlsm.drops == 1);
    REQUIRE(xlsm.dataset);
    CHECK(xlsm.dataset->recipe().format == "xlsx");
    CHECK(Dataset::sameContents(*fromXLSX, *table(xlsm)));
  });
}

// Excel stores a date as a number of days, marked a date only by the
// cell's format: dropped, it is the time of the rows, as the dates of a CSV
// file are.
TEST_CASE("an .xlsx of dates drops timed by them, the same as its .csv", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;

    // Ten days, in descending order as the USGS feed lists them
    const auto file = folder.styledSheet(
        "quakes.xlsx", R"(<numFmt numFmtId="165" formatCode="YYYY-MM-DD HH:MM:SS"/>)",
        R"(<xf numFmtId="0"/><xf numFmtId="165"/>)", R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>time</t></is></c><c r="B1" t="inlineStr"><is><t>mag</t></is></c></row>
<row r="2"><c r="A2" s="1"><v>45667.75</v></c><c r="B2"><v>2.5</v></c></row>
<row r="3"><c r="A3" s="1"><v>45662.5</v></c><c r="B3"><v>4</v></c></row>
<row r="4"><c r="A4" s="1"><v>45657.75</v></c><c r="B4"><v>1.5</v></c></row>)");
    const auto xlsx = drop(*doc, file);
    REQUIRE(xlsx.dataset);
    const auto& r = xlsx.dataset->recipe();
    CHECK(r.timeColumn == 0);
    CHECK(r.timeUnit == Dataset::TimeUnit::Iso8601);
    const auto fromXLSX = table(xlsx);
    REQUIRE(fromXLSX->rows == 3);
    CHECK(fromXLSX->time.back() - fromXLSX->time.front() == 10 * 86'400'000'000'000);

    const auto csv = drop(
        *doc, folder.file(
                  "quakes.csv", "time,mag\n2025-01-10T18:00:00Z,2.5\n"
                                "2025-01-05T12:00:00Z,4\n2024-12-31T18:00:00Z,1.5\n"));
    REQUIRE(csv.dataset);
    CHECK(csv.dataset->recipe().timeColumn == r.timeColumn);
    CHECK(csv.dataset->recipe().timeUnit == r.timeUnit);
    CHECK(Dataset::sameContents(*fromXLSX, *table(csv)));
  });
}

TEST_CASE("an .xlsx of several sheets drops the sheet picked", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;
    const auto file = folder.zip(
        "two.xlsx",
        {{"xl/workbook.xml", workbook(R"(
<sheet name="Notes" sheetId="1" r:id="rId1"/>
<sheet name="Table" sheetId="2" r:id="rId2"/>)")},
         {"xl/_rels/workbook.xml.rels",
          relationships(
              relationship("rId1", sheetRel, "worksheets/sheet1.xml")
              + relationship("rId2", sheetRel, "worksheets/sheet2.xml"))},
         {"xl/worksheets/sheet1.xml",
          worksheet(R"(<row r="1"><c r="A1" t="inlineStr"><is><t>n</t></is></c></row>
<row r="2"><c r="A2"><v>1</v></c></row>)")},
         {"xl/worksheets/sheet2.xml", worksheet(tableRows)}});

    SECTION("picked")
    {
      // Asked even with the dialog turned off: only the user knows which
      QStringList offered, before, after;
      DialogAnswer answer{[&](QWidget& w) {
        auto* d = expectDialog<Dataset::ImportDialog>(w);
        if(!d)
          return;
        auto* part = d->findChild<QComboBox*>("part");
        auto* time = d->findChild<QComboBox*>("timeColumn");
        if(!part || !time)
        {
          d->reject();
          return;
        }
        offered = items(*part);
        before = items(*time);
        part->setCurrentIndex(part->findText("Table"));
        // Probed again on a worker
        waitFor([&] { return !d->busy(); });
        after = items(*time);
        d->accept();
      }};
      const auto res = drop(*doc, file);
      CHECK(answer.asked);
      CHECK(offered == QStringList{"Notes", "Table"});
      CHECK(before == QStringList{"None", "n"});
      CHECK(after == QStringList{"None", "a", "b", "gap", "label"});
      CHECK(res.drops == 1);
      REQUIRE(res.dataset);
      CHECK(res.dataset->recipe().sheetOrDataset == "Table");
      checkTable(*table(res));
    }

    SECTION("cancelled")
    {
      DialogAnswer answer{[](QWidget& w) {
        if(auto* d = expectDialog<Dataset::ImportDialog>(w))
          d->reject();
      }};
      CHECK(drop(*doc, file).drops == 0);
      CHECK(answer.asked);
    }
  });
}

// The import dialog of an .xlsx offers its header and skipped rows, not a
// delimiter; rows skipped past the last one cannot be read, and are not
// imported; the sheet read without its header is what the preview shows.
TEST_CASE("an .xlsx in the import dialog: what it previews is what it reads", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    ctx.settings<Dataset::Settings::Model>().setShowImportDialog(true);
    Folder folder;
    const QString file = folder.oneSheet("table.xlsx", tableRows);

    bool offered = false, delimiter = true, refused = false, readAgain = false;
    QString reason;
    QStringList names;
    int previewRows = -1;
    DialogAnswer answer{[&](QWidget& w) {
      auto* d = expectDialog<Dataset::ImportDialog>(w);
      if(!d)
        return;
      auto* header = d->findChild<QCheckBox*>("header");
      auto* skip = d->findChild<QSpinBox*>("skipRows");
      auto* time = d->findChild<QComboBox*>("timeColumn");
      auto* preview = d->findChild<QTableWidget*>("preview");
      // Why the settings cannot be read: the warning under the summary
      auto* summary = d->findChild<QLabel*>("summaryWarning");
      auto* buttons = d->findChild<QDialogButtonBox*>();
      if(!header || !skip || !time || !preview || !summary || !buttons)
      {
        d->reject();
        return;
      }
      auto* ok = buttons->button(QDialogButtonBox::Ok);
      offered = header->isVisibleTo(d) && skip->isVisibleTo(d);
      delimiter = d->findChild<QComboBox*>("delimiter") != nullptr;

      skip->setValue(10);
      waitFor([&] { return !d->busy(); });
      refused = !ok->isEnabled();
      reason = summary->text();
      skip->setValue(0);
      waitFor([&] { return !d->busy(); });
      readAgain = ok->isEnabled();

      header->setChecked(false);
      waitFor([&] { return !d->busy(); });
      time->setCurrentIndex(time->findData(-1));
      previewRows = preview->rowCount();
      for(int c = 0; c < preview->columnCount(); c++)
        names.push_back(preview->horizontalHeaderItem(c)->text().section(QStringLiteral(" ("), 0, 0));
      d->accept();
    }};
    const auto res = drop(*doc, file);
    CHECK(answer.asked);
    CHECK(offered);
    CHECK_FALSE(delimiter);
    CHECK(refused);
    INFO(reason.toStdString());
    CHECK(reason.contains(QStringLiteral("has no cells")));
    CHECK(readAgain);

    REQUIRE(res.dataset);
    CHECK_FALSE(res.dataset->recipe().header);
    const auto t = table(res);
    CHECK(t->rows == previewRows);
    CHECK(t->rows == 4);
    QStringList read;
    for(const auto& c : t->columns)
      read.push_back(QString::fromStdString(c.name));
    CHECK(read == names);
    CHECK(t->value(0, 0) == ossia::value{std::string("a")});
  });
}

TEST_CASE("a damaged .xlsx says so and drops nothing", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;

    QString message;
    DialogAnswer answer{[&](QWidget& w) {
      if(auto* box = expectDialog<QMessageBox>(w))
      {
        message = box->text();
        box->close();
      }
    }};
    CHECK(drop(*doc, folder.file("broken.xlsx", "not a zip")).drops == 0);
    CHECK(answer.asked);
    CHECK(message.contains(u"broken.xlsx"));
  });
}

TEST_CASE("an .h5 drops as a Dataset of all the columns of a dataset", "[addons][hdf5][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;

    SECTION("one dataset: read without asking")
    {
      const auto file = h5(folder, "one.h5", [](HighFive::File& f) {
        f.createDataSet("/group/only", matrix);
      });
      DialogAnswer none{[](QWidget& w) { w.close(); }};
      const auto res = drop(*doc, file);
      CHECK_FALSE(none.asked);
      CHECK(res.drops == 1);
      REQUIRE(res.dataset);
      CHECK(res.dataset->recipe().format == "hdf5");
      CHECK(res.dataset->recipe().sheetOrDataset == "/group/only");
      checkMatrix(*table(res));
    }

    SECTION("several: the largest offered, the one picked")
    {
      const auto file = h5(folder, "two.h5", [](HighFive::File& f) {
        f.createDataSet("/a", std::vector<double>{1., 2.});
        f.createDataSet("/m", matrix);
      });
      QStringList offered;
      QString suggested;
      DialogAnswer answer{[&](QWidget& w) {
        auto* d = expectDialog<Dataset::ImportDialog>(w);
        if(!d)
          return;
        if(auto* part = d->findChild<QComboBox*>("part"))
        {
          offered = items(*part);
          suggested = part->currentData().toString();
          part->setCurrentIndex(part->findData(QStringLiteral("/a")));
          waitFor([&] { return !d->busy(); });
          d->accept();
        }
        else
          d->reject();
      }};
      const auto res = drop(*doc, file);
      CHECK(answer.asked);
      CHECK(offered == QStringList{"/a (2 rows, float64)", "/m (4 rows × 3 columns, float32)"});
      CHECK(suggested == "/m");
      CHECK(res.drops == 1);
      REQUIRE(res.dataset);
      CHECK(res.dataset->recipe().sheetOrDataset == "/a");
      const auto t = table(res);
      CHECK(names(*t) == std::vector<std::string>{"a"});
      CHECK(values(*t, 0) == std::vector<ossia::value>{1.f, 2.f});
    }

    SECTION("several, taken as suggested: the largest")
    {
      const auto file = h5(folder, "strain.h5", [](HighFive::File& f) {
        f.createDataSet("/quality/injections/Injmask", std::vector<uint32_t>(32, 1u));
        f.createDataSet("/strain/Strain", std::vector<double>(100, 0.25));
      });
      DialogAnswer answer{[&](QWidget& w) {
        if(auto* d = expectDialog<Dataset::ImportDialog>(w))
          d->accept();
      }};
      const auto res = drop(*doc, file);
      CHECK(answer.asked);
      REQUIRE(res.dataset);
      CHECK(res.dataset->recipe().sheetOrDataset == "/strain/Strain");
      const auto t = table(res);
      CHECK(names(*t) == std::vector<std::string>{"Strain"});
      CHECK(t->rows == 100);
    }

    SECTION("not an HDF5 file: an error, no drop")
    {
      QString message;
      DialogAnswer answer{[&](QWidget& w) {
        if(auto* box = expectDialog<QMessageBox>(w))
        {
          message = box->text();
          box->close();
        }
      }};
      CHECK(drop(*doc, folder.file("broken.h5", "not hdf5")).drops == 0);
      CHECK(answer.asked);
      CHECK(message.contains(u"broken.h5"));
    }
  });
}

TEST_CASE("a NetCDF file drops as a Dataset of a variable and its time", "[addons][netcdf][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    Folder folder;
    auto copy = [&](const char* name) {
      const QString path = folder.dir.filePath(name);
      REQUIRE(QFile::copy(QStringLiteral(NETCDF_FIXTURES "/") + name, path));
      return path;
    };

    SECTION("one variable: read without asking, its dates as the time")
    {
      const auto file = copy("epoch.nc");
      DialogAnswer none{[](QWidget& w) { w.close(); }};
      const auto res = drop(*doc, file);
      CHECK_FALSE(none.asked);
      CHECK(res.drops == 1);
      REQUIRE(res.dataset);
      CHECK(res.dataset->recipe().format == "netcdf");
      CHECK(res.dataset->recipe().sheetOrDataset == "/v");
      CHECK(res.dataset->recipe().timeColumn == 0);
      const auto t = table(res);
      CHECK(names(*t) == std::vector<std::string>{"v"});
      REQUIRE(t->rows == 3);
      CHECK(t->time.size() == 3);
      CHECK(values(*t, 0) == std::vector<ossia::value>{0.5f, 1.5f, 2.5f});
    }

    SECTION("several: the one picked")
    {
      const auto file = copy("weather.nc");
      QStringList offered;
      DialogAnswer answer{[&](QWidget& w) {
        auto* d = expectDialog<Dataset::ImportDialog>(w);
        if(!d)
          return;
        if(auto* part = d->findChild<QComboBox*>("part"))
        {
          offered = items(*part);
          part->setCurrentIndex(part->findData(QStringLiteral("/wind")));
          waitFor([&] { return !d->busy(); });
          d->accept();
        }
        else
          d->reject();
      }};
      const auto res = drop(*doc, file);
      CHECK(answer.asked);
      CHECK(
          offered
          == QStringList{
              "/count (6 rows, int32)", "/sub/pressure (6 rows, float64)",
              "/temp (6 rows, int16)", "/wind (6 rows × 3 columns, float32)"});
      REQUIRE(res.dataset);
      CHECK(res.dataset->recipe().sheetOrDataset == "/wind");
      const auto t = table(res);
      CHECK(names(*t) == std::vector<std::string>{"wind_0", "wind_1", "wind_2"});
      CHECK(t->time.size() == 6);
      CHECK(t->columns[1].nonFinite == 1);
    }

    SECTION("NetCDF-3: an error, no drop")
    {
      const auto file = copy("classic.nc");
      QString message;
      DialogAnswer answer{[&](QWidget& w) {
        if(auto* box = expectDialog<QMessageBox>(w))
        {
          message = box->text();
          box->close();
        }
      }};
      CHECK(drop(*doc, file).drops == 0);
      CHECK(answer.asked);
      CHECK(message.contains(u"NetCDF-3"));
    }
  });
}

namespace
{
//! With DATASET_SCREEN_DIR set, @p w saved there as @p name.png
void screenshot(QWidget& w, const QString& name)
{
  const QString out = qEnvironmentVariable("DATASET_SCREEN_DIR");
  if(out.isEmpty())
    return;
  QDir{}.mkpath(out);
  QCoreApplication::processEvents();
  w.grab().save(out + "/" + name + ".png");
}
}

// A GWOSC strain file of the samples (SCORE_DATASET_SAMPLES, skipped when it
// is unset), as dropped: the strain is suggested, not the 32-row mask that
// comes first by path, and each dataset is offered with what it holds. Then
// in the editor, another dataset chosen and undone.
TEST_CASE("a GWOSC strain file offers its strain", "[addons][hdf5][drop][app][samples]")
{
  const QString samples = qEnvironmentVariable("SCORE_DATASET_SAMPLES");
  const QString file
      = samples + "/hdf5/gwosc_GW150914_H-H1_GWOSC_4KHZ_R1-1126259447-32.hdf5";
  if(samples.isEmpty() || !QFileInfo::exists(file))
    SKIP("SCORE_DATASET_SAMPLES is not set, or has no GWOSC file");

  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);

    QStringList offered;
    QString suggested;
    DialogAnswer answer{[&](QWidget& w) {
      auto* d = expectDialog<Dataset::ImportDialog>(w);
      if(!d)
        return;
      if(auto* part = d->findChild<QComboBox*>("part"))
      {
        offered = items(*part);
        suggested = part->currentData().toString();
        screenshot(*d, "import-ligo");
        part->showPopup();
        if(auto* popup = part->view()->window())
          screenshot(*popup, "import-ligo-tables");
        part->hidePopup();
      }
      d->accept();
    }};
    const auto res = drop(*doc, file);
    CHECK(answer.asked);
    CHECK(
        offered
        == QStringList{
            "/quality/injections/Injmask (32 rows, uint32)",
            "/quality/simple/DQmask (32 rows, uint32)",
            "/strain/Strain (" + QLocale{}.toString(131072) + " rows, float64)"});
    CHECK(suggested == "/strain/Strain");
    REQUIRE(res.dataset);
    auto& data = *res.dataset;
    CHECK(data.recipe().sheetOrDataset == "/strain/Strain");
    CHECK(table(res)->rows == 131072);

    // In the editor: another dataset, one step, undone
    Dataset::SettingsTabs tabs{data, doc->context(), nullptr};
    REQUIRE(waitFor([&] { return !tabs.busy(); }));
    auto* part = tabs.findChild<QComboBox*>("part");
    REQUIRE(part);
    CHECK(part->isVisibleTo(&tabs));
    CHECK(items(*part) == offered);
    CHECK(part->currentData().toString() == "/strain/Strain");
    tabs.resize(640, 420);
    tabs.show();
    screenshot(tabs, "editor-ligo-source");

    auto& stack = doc->commandStack();
    const int before = stack.currentIndex();
    part->setCurrentIndex(part->findData(QStringLiteral("/quality/simple/DQmask")));
    REQUIRE(waitFor([&] { return !tabs.busy(); }));
    CHECK(stack.currentIndex() == before + 1);
    CHECK(data.recipe().sheetOrDataset == "/quality/simple/DQmask");
    REQUIRE(waitFor([&] {
      return data.status() == Dataset::ProcessModel::Status::Ready && data.table()
             && data.table()->rows == 32;
    }));
    stack.undo();
    CHECK(data.recipe().sheetOrDataset == "/strain/Strain");
    REQUIRE(waitFor([&] {
      return data.status() == Dataset::ProcessModel::Status::Ready && data.table()
             && data.table()->rows == 131072;
    }));
    tabs.hide();
  });
}

// A workbook whose styles and shared strings are cut short drops anyway; the
// import dialog says, under its summary, that dates may show as numbers and
// that text is missing, and so does the inspector of the Dataset made.
TEST_CASE("an .xlsx of damaged styles and text drops, and says what is missing", "[addons][xlsx][drop][app][damaged]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    noImportDialog(ctx);
    ctx.settings<Dataset::Settings::Model>().setShowImportDialog(true);
    Folder folder;
    const QString file = folder.textAndDate(
        "damaged.xlsx", "<sst><si><t>day</t></si><si><t>na",
        R"(<styleSheet><cellXfs><xf numFmtId="0"/><xf num)");
    const QString stylesNote
        = QStringLiteral("The workbook's styles could not be read: dates may show as numbers");
    const QString textNote = QStringLiteral(
        "Part of the workbook's text could not be read: some text cells are empty");

    QString warning;
    bool shown = false, accepted = false;
    DialogAnswer answer{[&](QWidget& w) {
      auto* d = expectDialog<Dataset::ImportDialog>(w);
      if(!d)
        return;
      waitFor([&] { return !d->busy(); });
      auto* summary = d->findChild<QLabel*>("summaryWarning");
      auto* buttons = d->findChild<QDialogButtonBox*>();
      if(!summary || !buttons)
      {
        d->reject();
        return;
      }
      warning = summary->text();
      shown = summary->isVisibleTo(d);
      accepted = buttons->button(QDialogButtonBox::Ok)->isEnabled();
      screenshot(*d, QStringLiteral("xlsx-damaged-import-dialog"));
      d->accept();
    }};
    const auto res = drop(*doc, file);
    CHECK(answer.asked);
    CHECK(shown);
    INFO(warning.toStdString());
    CHECK(warning.contains(stylesNote));
    CHECK(warning.contains(textNote));
    CHECK(accepted);

    REQUIRE(res.dataset);
    const auto t = table(res);
    CHECK(Dataset::malformedText(t->malformed) == stylesNote + QChar('\n') + textNote);
    CHECK(t->value(0, 0) == ossia::value{45292});

    Dataset::SettingsTabs tabs{*res.dataset, doc->context(), nullptr};
    auto* label = tabs.findChild<QLabel*>(QStringLiteral("malformed"));
    REQUIRE(label);
    CHECK(label->isVisibleTo(&tabs));
    CHECK(label->text() == stylesNote + QChar('\n') + textNote);
  });
}
