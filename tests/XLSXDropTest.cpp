// An .xlsx dropped on the timeline gives what the same table dropped as a .csv
// gives: one automation per column, normalized to [0, 1], with the column's
// min and max as its range. Dropped through score's own drop handlers, with the
// add-on loaded as a plug-in.

#include "XLSXTestWorkbook.hpp"

#include <Process/Drop/ProcessDropHandler.hpp>
#include <Process/Process.hpp>

#include <Automation/AutomationModel.hpp>
#include <Curve/CurveModel.hpp>
#include <Curve/Segment/CurveSegmentModel.hpp>
#include <Scenario/Commands/CommandAPI.hpp>
#include <Scenario/Commands/Interval/AddProcessToInterval.hpp>
#include <Scenario/Document/Interval/IntervalModel.hpp>
#include <Scenario/Process/ScenarioModel.hpp>

#include <score/application/GUIApplicationContext.hpp>
#include <score/command/Dispatchers/MacroCommandDispatcher.hpp>

#include <core/document/Document.hpp>

#include <QApplication>
#include <QInputDialog>
#include <QMessageBox>
#include <QMimeData>
#include <QTimer>
#include <QUrl>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <score_test/App.hpp>
#include <score_test/Document.hpp>
#include <score_test/Project.hpp>

#include <functional>
#include <string>
#include <vector>

using Catch::Approx;
using namespace xlsx_test;

namespace
{
struct DroppedAutomation
{
  std::string name;
  double min{};
  double max{};
  std::vector<QPointF> points;
};

Scenario::ProcessModel* mainScenario(score::Document& doc)
{
  for(auto& p : score::test::base_interval(doc).processes)
    if(auto s = qobject_cast<Scenario::ProcessModel*>(&p))
      return s;
  return nullptr;
}

//! `file` dropped in an empty spot of the main scenario: each drop's process
//! in a new box, set up as the drop says.
std::vector<DroppedAutomation> drop(score::Document& doc, const QString& file)
{
  auto* scenario = mainScenario(doc);
  REQUIRE(scenario);

  QMimeData mime;
  mime.setUrls({QUrl::fromLocalFile(file)});
  const auto& handlers = doc.context().app.interfaces<Process::ProcessDropHandlerList>();
  auto drops = handlers.getDrop(mime, doc.context());

  std::vector<DroppedAutomation> res;
  res.reserve(drops.size());
  Scenario::Command::Macro m{new Scenario::Command::AddProcessInNewBoxMacro, doc.context()};
  for(auto& d : drops)
  {
    auto& box = m.createBox(
        *scenario, TimeVal::fromMsecs(1000), TimeVal::fromMsecs(2000), 0.1);
    auto* p = m.createProcessInNewSlot(box, d.creation);
    REQUIRE(p);
    score::Dispatcher_T disp{m};
    d.setup(*p, disp);

    auto* automation = qobject_cast<Automation::ProcessModel*>(p);
    REQUIRE(automation);
    DroppedAutomation a{d.creation.prettyName.toStdString(), automation->min(),
                        automation->max(), {}};
    const auto& segments = automation->curve().sortedSegments();
    if(!segments.empty())
      a.points.push_back(segments.front()->start());
    for(const auto* s : segments)
      a.points.push_back(s->end());
    res.push_back(std::move(a));
  }
  m.commit();
  return res;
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

// Columns: increasing, increasing from 10, a hole in the middle, text.
const QByteArray tableRows = R"(
<row r="1"><c r="A1" t="inlineStr"><is><t>a</t></is></c><c r="B1" t="inlineStr"><is><t>b</t></is></c><c r="C1" t="inlineStr"><is><t>gap</t></is></c><c r="D1" t="inlineStr"><is><t>label</t></is></c></row>
<row r="2"><c r="A2"><v>0</v></c><c r="B2"><v>10</v></c><c r="C2"><v>1</v></c><c r="D2" t="inlineStr"><is><t>x</t></is></c></row>
<row r="3"><c r="A3"><v>5</v></c><c r="B3"><v>20</v></c><c r="C3"><v>inf</v></c><c r="D3" t="inlineStr"><is><t>y</t></is></c></row>
<row r="4"><c r="A4"><v>10</v></c><c r="B4"><v>30</v></c><c r="C4"><v>3</v></c><c r="D4" t="inlineStr"><is><t>z</t></is></c></row>)";

const QByteArray tableCSV = "a,b,gap,label\n0,10,1,x\n5,20,inf,y\n10,30,3,z\n";

void checkTable(const std::vector<DroppedAutomation>& res)
{
  REQUIRE(res.size() == 4);
  const std::vector<QPointF> ramp{{0., 0.}, {0.5, 0.5}, {1., 1.}};

  CHECK(res[0].name == "a");
  CHECK(res[0].min == Approx(0.));
  CHECK(res[0].max == Approx(10.));
  CHECK(res[0].points == ramp);

  CHECK(res[1].name == "b");
  CHECK(res[1].min == Approx(10.));
  CHECK(res[1].max == Approx(30.));
  CHECK(res[1].points == ramp);

  // The hole stays out of the range and out of the curve.
  CHECK(res[2].name == "gap");
  CHECK(res[2].min == Approx(1.));
  CHECK(res[2].max == Approx(3.));
  CHECK(res[2].points == std::vector<QPointF>{{0., 0.}, {1., 1.}});

  // Text reads as 0: a flat automation, as a CSV text column gives.
  CHECK(res[3].name == "label");
  CHECK(res[3].min == Approx(0.));
  CHECK(res[3].max == Approx(0.));
  CHECK(res[3].points == std::vector<QPointF>{{0., 0.}, {0.5, 0.}, {1., 0.}});
}

void checkSame(const std::vector<DroppedAutomation>& a, const std::vector<DroppedAutomation>& b)
{
  REQUIRE(a.size() == b.size());
  for(std::size_t i = 0; i < a.size(); i++)
  {
    INFO("column " << i);
    CHECK(a[i].name == b[i].name);
    CHECK(a[i].min == b[i].min);
    CHECK(a[i].max == b[i].max);
    CHECK(a[i].points == b[i].points);
  }
}
}

TEST_CASE("an .xlsx drops as the same table in .csv does", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    Folder folder;

    const auto xlsx = drop(*doc, folder.oneSheet("table.xlsx", tableRows));
    const auto csv = drop(*doc, folder.file("table.csv", tableCSV));
    checkTable(xlsx);
    checkTable(csv);
    checkSame(xlsx, csv);

    // .xlsm is the same format with macros, which are not read.
    checkSame(drop(*doc, folder.oneSheet("table.xlsm", tableRows)), xlsx);
  });
}

TEST_CASE("a .csv with short rows drops as it always has", "[addons][csv][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    Folder folder;

    // A short row leaves no gap: the next values of its missing columns move
    // up. A value past the header's columns is not read.
    const auto res = drop(
        *doc, folder.file("short.csv", "a,b,c\n1,10,100\n2,20\n3\n4,40,400,4000\n"));
    REQUIRE(res.size() == 3);
    auto checkPoints = [](const DroppedAutomation& a, const std::vector<QPointF>& expected) {
      INFO(a.name);
      REQUIRE(a.points.size() == expected.size());
      for(std::size_t i = 0; i < expected.size(); i++)
      {
        CHECK(a.points[i].x() == Approx(expected[i].x()));
        CHECK(a.points[i].y() == Approx(expected[i].y()));
      }
    };

    CHECK(res[0].name == "a");
    CHECK(res[0].min == Approx(1.));
    CHECK(res[0].max == Approx(4.));
    checkPoints(res[0], {{0., 0.}, {1. / 3, 1. / 3}, {2. / 3, 2. / 3}, {1., 1.}});

    CHECK(res[1].name == "b");
    CHECK(res[1].min == Approx(10.));
    CHECK(res[1].max == Approx(40.));
    checkPoints(res[1], {{0., 0.}, {0.5, 1. / 3}, {1., 1.}});

    CHECK(res[2].name == "c");
    CHECK(res[2].min == Approx(100.));
    CHECK(res[2].max == Approx(400.));
    checkPoints(res[2], {{0., 0.}, {1., 1.}});
  });
}

TEST_CASE("an .xlsx of several sheets drops the sheet picked", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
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
      QStringList offered;
      DialogAnswer answer{[&](QWidget& w) {
        auto* dialog = expectDialog<QInputDialog>(w);
        if(!dialog)
          return;
        CHECK(dialog->labelText().contains(u"two.xlsx"));
        offered = dialog->comboBoxItems();
        dialog->setTextValue(QStringLiteral("Table"));
        dialog->accept();
      }};
      const auto res = drop(*doc, file);
      CHECK(answer.asked);
      CHECK(offered == QStringList{"Notes", "Table"});
      checkTable(res);
    }

    SECTION("cancelled")
    {
      DialogAnswer answer{[](QWidget& w) {
        if(auto* dialog = expectDialog<QInputDialog>(w))
          dialog->reject();
      }};
      CHECK(drop(*doc, file).empty());
      CHECK(answer.asked);
    }
  });
}

TEST_CASE("a damaged .xlsx says so and drops nothing", "[addons][xlsx][drop][app]")
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    Folder folder;

    QString message;
    DialogAnswer answer{[&](QWidget& w) {
      if(auto* box = expectDialog<QMessageBox>(w))
      {
        message = box->text();
        box->close();
      }
    }};
    CHECK(drop(*doc, folder.file("broken.xlsx", "not a zip")).empty());
    CHECK(answer.asked);
    CHECK(message.contains(u"broken.xlsx"));
  });
}
