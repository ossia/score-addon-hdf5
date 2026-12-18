// The HDF5 processes driven as score drives them, through the avnd binding:
// the file and path controls set from the model, the node ticked as the
// execution thread ticks it. What the ticks may not do once the dataset is
// loaded: allocate, or enter HDF5.

#include <Process/Dataflow/WidgetInlets.hpp>

#include <Scenario/Document/Interval/IntervalExecution.hpp>
#include <Scenario/Document/Interval/IntervalModel.hpp>

#include <Execution/BaseScenarioComponent.hpp>
#include <Execution/DocumentPlugin.hpp>

#include <core/document/Document.hpp>

#include <ossia/dataflow/execution_state.hpp>
#include <ossia/dataflow/graph_node.hpp>
#include <ossia/dataflow/port.hpp>
#include <ossia/detail/thread.hpp>
#include <ossia/network/value/format_value.hpp>

#include <QApplication>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>

#include <Crousti/Executor.hpp>
#include <Crousti/WorkerBinding.hpp>
#include <DataReader/HDF5Audio.hpp>
#include <DataReader/HDF5DataReader.hpp>
#include <DataReader/HDF5Texture.hpp>
#include <catch2/catch_test_macros.hpp>
#include <highfive/highfive.hpp>
#include <score_test/App.hpp>
#include <score_test/Document.hpp>
#include <score_test/Execution.hpp>
#include <score_test/Project.hpp>

#include "AllocCounter.hpp"

#include <atomic>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#if defined(__linux__)
#include <dlfcn.h>
#endif

// Counts the calls into HDF5 that a thread makes while counting: the entry
// points HighFive goes through to open, select and read, interposed in this
// executable (which exports them) ahead of the HDF5 library.
namespace h5count
{
inline constinit thread_local bool counting = false;
inline std::atomic<int> calls{0};
struct scope
{
  scope() noexcept
  {
    calls = 0;
    counting = true;
  }
  ~scope() { counting = false; }
  int count() const noexcept { return calls.load(); }
};
}

#if defined(__linux__)
#define SCORE_H5_INTERPOSE(ret, name, params, args)                                \
  extern "C" __attribute__((visibility("default"))) ret name params                \
  {                                                                                \
    if(h5count::counting)                                                          \
      h5count::calls++;                                                            \
    static const auto real = reinterpret_cast<ret(*) params>(dlsym(RTLD_NEXT, #name)); \
    return real args;                                                              \
  }
SCORE_H5_INTERPOSE(hid_t, H5Fopen, (const char* f, unsigned fl, hid_t fapl), (f, fl, fapl))
SCORE_H5_INTERPOSE(hid_t, H5Dopen2, (hid_t loc, const char* name, hid_t dapl), (loc, name, dapl))
SCORE_H5_INTERPOSE(hid_t, H5Dget_space, (hid_t d), (d))
SCORE_H5_INTERPOSE(
    herr_t, H5Dread, (hid_t d, hid_t mt, hid_t ms, hid_t fs, hid_t x, void* buf),
    (d, mt, ms, fs, x, buf))
SCORE_H5_INTERPOSE(
    herr_t, H5Sselect_hyperslab,
    (hid_t s, H5S_seloper_t op, const hsize_t* start, const hsize_t* stride,
     const hsize_t* count, const hsize_t* block),
    (s, op, start, stride, count, block))
#undef SCORE_H5_INTERPOSE
#endif

template <>
struct Catch::StringMaker<ossia::value>
{
  static std::string convert(const ossia::value& v) { return fmt::format("{}", v); }
};

namespace
{
using score::test::run_exec;

const QString reader_uuid = QStringLiteral("9b799392-6ec5-4255-b2b9-02c087722f68");
const QString audio_uuid = QStringLiteral("a8b4c5d6-e7f8-9012-3456-789abcdef012");

constexpr int signal_length = 48000;
double signal_at(int i)
{
  return std::sin(i * 0.001) * 0.5 + i * 1e-6;
}

//! A file with rows of 2 and 6 columns, an audio signal, an empty dataset,
//! and text, which no read into numbers converts
struct Fixture
{
  QTemporaryDir dir;
  std::string path = dir.filePath("exec.h5").toStdString();

  Fixture()
  {
    REQUIRE(dir.isValid());
    HighFive::File f{path, HighFive::File::Truncate};
    std::vector<std::vector<float>> rows, wide;
    for(int r = 0; r < 1000; r++)
    {
      rows.push_back({float(r), float(-r)});
      std::vector<float> w;
      for(int c = 0; c < 6; c++)
        w.push_back(r * 10.f + c);
      wide.push_back(std::move(w));
    }
    f.createDataSet("/rows", rows);
    f.createDataSet("/wide", wide);
    std::vector<double> signal(signal_length);
    for(int i = 0; i < signal_length; i++)
      signal[i] = signal_at(i);
    f.createDataSet("/signal", signal);
    std::vector<double> ramp(signal_length);
    for(int i = 0; i < signal_length; i++)
      ramp[i] = double(i) / signal_length;
    f.createDataSet("/ramp", ramp);
    std::vector<std::vector<double>> stereo(signal_length, std::vector<double>(2));
    for(int i = 0; i < signal_length; i++)
      stereo[i] = {signal_at(i), -signal_at(i)};
    f.createDataSet("/stereo", stereo);

    // 10 frames of 3 x 4 pixels
    using frame_t = std::vector<std::vector<std::vector<float>>>;
    std::vector<frame_t> frames(
        frame_count, frame_t(height, std::vector<std::vector<float>>(width, std::vector<float>(3))));
    for(int fr = 0; fr < frame_count; fr++)
      for(int y = 0; y < height; y++)
        for(int x = 0; x < width; x++)
          for(int c = 0; c < 3; c++)
            frames[fr][y][x][c] = (pixel(fr, y, x, c) + 0.25f) / 255.f;
    f.createDataSet("/frames", frames);

    f.createDataSet<float>("/empty", HighFive::DataSpace({0, 2}));
    f.createDataSet<std::string>("/text", HighFive::DataSpace({3, 1}));
    f.createDataSet<std::string>("/textframes", HighFive::DataSpace({2, 2, 2, 3}));
  }

  static constexpr int frame_count = 10;
  static constexpr int height = 3;
  static constexpr int width = 4;
  static int pixel(int fr, int y, int x, int c) { return ((fr * 16 + y * 4 + x) * 3 + c) % 256; }
};

//! Every test starts with the default budget
struct budget
{
  explicit budget(std::size_t b) { DataReader::setHDF5MemoryBudget(b); }
  ~budget() { DataReader::setHDF5MemoryBudget(256 * 1024 * 1024); }
};

template <typename T>
struct exec
{
  Process::ProcessModel& proc;
  Execution::DocumentPlugin& plug;
  std::shared_ptr<Execution::ProcessComponent> comp;
  oscr::safe_node<T>& node;
  int64_t date{};

  //! What the last tick did on the execution thread
  int allocations{};
  int hdf5_calls{};

  T& object() { return node.impl.effect; }

  Process::ControlInlet& control(int i)
  {
    auto* c = qobject_cast<Process::ControlInlet*>(proc.inlets()[i]);
    REQUIRE(c);
    return *c;
  }

  //! The inspector: the model inlet; applied from the execution queue.
  void gui(int i, const ossia::value& v)
  {
    control(i).setValue(v);
    run_exec(plug);
  }

  //! A cable, or an address on the port: a value in the execution port.
  void port(int i, const ossia::value& v)
  {
    auto* in = static_cast<ossia::value_inlet*>(node.root_inputs()[i]);
    (*in)->write_value(v, 0);
  }

  //! `frames` from `offset` in the period: the second part of a split block
  void tick(int frames = 64, int offset = 0)
  {
    auto& es = *plug.context().execState;
    const double rate = es.sampleRate;
    // The audio thread writes the period's frames on each tick
    if(offset + frames > 0)
      es.bufferSize = offset + frames;
    const auto to_flicks = [&](int64_t samples) {
      return ossia::time_value{int64_t(samples * ossia::flicks_per_second<double> / rate)};
    };
    ossia::token_request tk;
    tk.prev_date = to_flicks(date);
    tk.date = to_flicks(date + frames);
    tk.start_sample = offset;
    tk.length_sample = frames;
    date += frames;

    ossia::set_thread_pinned(ossia::thread_type::Audio, 0);
    {
      h5count::scope h5;
      alloc_counter::scope allocs;
      node.run(tk, ossia::exec_state_facade{plug.context().execState.get()});
      allocations = allocs.allocations();
      hdf5_calls = h5.count();
    }
    ossia::set_thread_pinned(ossia::thread_type::Ui, 0);

    for(auto* in : node.root_inputs())
      if(auto* vi = in->template target<ossia::value_port>())
        vi->clear();
  }

  std::optional<ossia::value> value(int o = 0)
  {
    auto* vo = node.root_outputs()[o]->template target<ossia::value_port>();
    REQUIRE(vo);
    std::optional<ossia::value> r;
    if(!vo->get_data().empty())
      r = vo->get_data().back().value;
    vo->clear();
    return r;
  }

  const ossia::audio_port& audio(int o = 0)
  {
    auto* ao = node.root_outputs()[o]->template target<ossia::audio_port>();
    REQUIRE(ao);
    return *ao;
  }

  //! Lets the worker and the event loop run until the object no longer waits
  //! for its worker. The results are applied by ticks of no frames, which do
  //! not run the object.
  template <typename F>
  void settle(F&& waiting)
  {
    for(int k = 0; k < 5000 && waiting(); k++)
    {
      QThread::msleep(1);
      QCoreApplication::processEvents();
      tick(0);
    }
  }

  //! Lets the worker and the event loop run between ticks until `done`.
  template <typename F>
  bool tick_until(F&& done, int frames = 64)
  {
    for(int k = 0; k < 2000; k++)
    {
      QCoreApplication::processEvents();
      tick(frames);
      if(done())
        return true;
      QThread::msleep(1);
    }
    return false;
  }
};

template <typename T, typename F>
void with(const QString& uuid, F&& f)
{
  score::test::run_in_app([&](const score::GUIApplicationContext& ctx) {
    auto* doc = score::test::new_document(ctx);
    REQUIRE(doc);
    auto* proc = score::test::add_process(*doc, uuid, {});
    REQUIRE(proc);

    auto& plug = doc->context().plugin<Execution::DocumentPlugin>();
    plug.reload(true, score::test::base_interval(*doc));
    run_exec(plug);
    REQUIRE(plug.baseScenario());
    auto& procs = plug.baseScenario()->baseInterval().processes();
    auto it = procs.find(proc->id());
    REQUIRE(it != procs.end());
    REQUIRE(it->second->node);
    auto comp = it->second;
    exec<T> e{*proc, plug, comp, static_cast<oscr::safe_node<T>&>(*comp->node)};
    f(e);
    QApplication::processEvents();
  });
}
}

TEST_CASE("the HDF5 calls of this thread are counted", "[addons][hdf5][execution]")
{
#if defined(__linux__)
  const Fixture fx;
  h5count::scope h5;
  HighFive::File f{fx.path, HighFive::File::ReadOnly};
  float v{};
  f.getDataSet("/rows").select({0, 0}, {1, 1}).read(v);
  CHECK(h5.count() >= 3);
#else
  SKIP("HDF5 entry points are interposed on Linux only");
#endif
}

// HDF5 Reader inlets: HDF5 file, Path, Percentage
TEST_CASE("the HDF5 Reader reads rows from memory", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_Reader1D>(reader_uuid, [&](auto& e) {
    e.gui(1, std::string("/rows"));
    e.gui(2, 0.5f);
    e.gui(0, fx.path);

    const ossia::value expected{ossia::vec2f{500.f, -500.f}};
    REQUIRE(e.tick_until([&] { return e.value() == expected; }));

    for(int i = 0; i < 100; i++)
    {
      INFO("tick " << i);
      const int row = (i * 37) % 1000;
      e.port(2, float(row + 0.5f) / 1000.f);
      e.tick();
      CHECK(e.value() == ossia::value{ossia::vec2f{float(row), float(-row)}});
      CHECK(e.allocations == 0);
      CHECK(e.hdf5_calls == 0);
    }
  });
}

// HDF5 Audio Reader inlets: HDF5 file, Path, Position, Input Sample Rate,
// Channels, Loop Duration
TEST_CASE("the HDF5 Audio Reader plays samples from memory", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    e.gui(3, float(rate));
    e.gui(1, std::string("/signal"));
    e.gui(0, fx.path);

    constexpr int frames = 64;
    const auto start_of = [&](float pos) {
      return std::clamp(int(pos * (signal_length - frames)), 0, signal_length - frames);
    };
    const auto plays_from = [&](int start) {
      const auto& out = e.audio().get();
      if(out.empty() || out[0].size() < std::size_t(frames))
        return false;
      for(int i = 0; i < frames; i++)
        if(out[0][i] != signal_at(start + i))
          return false;
      return true;
    };

    e.gui(2, 0.25f);
    REQUIRE(e.tick_until([&] { return plays_from(start_of(0.25f)); }, frames));

    for(int i = 0; i < 100; i++)
    {
      INFO("tick " << i);
      const float pos = 0.25f + i * 0.005f;
      e.port(2, pos);
      e.tick(frames);
      CHECK(plays_from(start_of(pos)));
      CHECK(e.allocations == 0);
      CHECK(e.hdf5_calls == 0);
    }
  });
}

TEST_CASE("the HDF5 Reader outputs rows of more than 4 columns as lists", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_Reader1D>(reader_uuid, [&](auto& e) {
    e.gui(1, std::string("/wide"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);

    const auto row_of = [](int r) {
      std::vector<ossia::value> l;
      for(int c = 0; c < 6; c++)
        l.push_back(r * 10.f + c);
      return ossia::value{std::move(l)};
    };
    REQUIRE(e.tick_until([&] { return e.value() == row_of(0); }));

    for(int i = 0; i < 20; i++)
    {
      INFO("tick " << i);
      const int row = (i * 53) % 1000;
      e.port(2, float(row + 0.5f) / 1000.f);
      e.tick();
      CHECK(e.value() == row_of(row));
      // The list the outlet gets is a copy: that allocates, the read does not.
      CHECK(e.hdf5_calls == 0);
    }
  });
}

TEST_CASE("the HDF5 Reader outputs nothing from a dataset it cannot read", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_Reader1D>(reader_uuid, [&](auto& e) {
    e.gui(2, 0.5f);
    e.gui(0, fx.path);
    for(auto path : {"/empty", "/text", "/nothing"})
    {
      INFO(path);
      e.gui(1, std::string(path));
      for(int i = 0; i < 20; i++)
      {
        QCoreApplication::processEvents();
        e.tick();
        CHECK_FALSE(e.value());
        CHECK(e.hdf5_calls == 0);
        QThread::msleep(1);
      }
      CHECK_FALSE(e.object().rows);
    }

    // And reads again once given a dataset it can read
    e.gui(1, std::string("/rows"));
    const ossia::value expected{ossia::vec2f{500.f, -500.f}};
    CHECK(e.tick_until([&] { return e.value() == expected; }));
  });
}

TEST_CASE("the HDF5 Reader reads a dataset larger than its budget in windows", "[addons][hdf5][execution]")
{
  const Fixture fx;
  // 100 rows of 2 floats
  const budget b{800};
  with<DataReader::HDF5_Reader1D>(reader_uuid, [&](auto& e) {
    e.gui(1, std::string("/rows"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);
    REQUIRE(e.tick_until([&] { return e.value() == ossia::value{ossia::vec2f{0.f, 0.f}}; }));
    REQUIRE(e.object().rows);
    CHECK(e.object().rows->count == 100);

    // Forward through the whole dataset, then back: each window is asked for
    // before the rows leave the one in memory.
    int hdf5_calls = 0;
    for(int i = 0; i < 1400; i++)
    {
      const int row = i < 1000 ? i : 1999 - i;
      e.port(2, float(row + 0.5f) / 1000.f);
      e.tick();
      hdf5_calls += e.hdf5_calls;
      const auto v = e.value();
      if(v != ossia::value{ossia::vec2f{float(row), float(-row)}})
      {
        FAIL_CHECK("row " << row << ": " << (v ? fmt::format("{}", *v) : "nothing"));
        break;
      }
      e.settle([&] { return e.object().window_requested; });
    }
    CHECK(e.object().missed == 0);
    CHECK(hdf5_calls == 0);
    CHECK(e.object().rows->count == 100);
  });
}

TEST_CASE("the HDF5 Audio Reader plays a mono dataset on every channel", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    e.gui(3, float(rate));
    e.gui(4, 2);
    e.gui(1, std::string("/signal"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);

    constexpr int frames = 64;
    const auto plays = [&](int start, auto&& sample) {
      const auto& out = e.audio().get();
      if(out.size() != 2)
        return false;
      for(int c = 0; c < 2; c++)
        for(int i = 0; i < frames; i++)
          if(out[c][i] != sample(c, start + i))
            return false;
      return true;
    };
    const auto mono = [](int, int i) { return signal_at(i); };
    REQUIRE(e.tick_until([&] { return plays(0, mono); }, frames));

    // And a dataset of two columns as two channels
    e.gui(1, std::string("/stereo"));
    const auto stereo = [](int c, int i) { return c == 0 ? signal_at(i) : -signal_at(i); };
    REQUIRE(e.tick_until([&] { return plays(0, stereo); }, frames));
    for(int i = 0; i < 20; i++)
    {
      e.tick(frames);
      CHECK(plays(0, stereo));
      CHECK(e.allocations == 0);
      CHECK(e.hdf5_calls == 0);
    }
  });
}

TEST_CASE("the HDF5 Audio Reader resamples from memory", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    // Two input frames per output frame: the ramp goes up twice as fast
    e.gui(3, float(2. * rate));
    e.gui(1, std::string("/ramp"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);

    constexpr int frames = 64;
    constexpr int n_in = 2 * frames;
    const auto position = [&](int k) {
      return float(double(k * n_in) / (signal_length - n_in));
    };
    const auto nonzero = [&] {
      const auto& out = e.audio().get();
      return !out.empty() && out[0][frames - 1] != 0.;
    };
    REQUIRE(e.tick_until(nonzero, frames));
    REQUIRE(e.object().resampler);

    // Played as the position goes forward with the input: once the resampler
    // has settled, a ramp of slope 2 / N per output frame, across the ticks
    const double slope = 2. / signal_length;
    double previous = -1.;
    int bad = 0;
    for(int k = 0; k < 60; k++)
    {
      e.port(2, position(k));
      e.tick(frames);
      CHECK(e.allocations == 0);
      CHECK(e.hdf5_calls == 0);
      const auto& ch = e.audio().get()[0];
      for(int i = 0; i < frames; i++)
      {
        if(k >= 10 && previous >= 0. && std::abs(ch[i] - previous - slope) > slope * 0.01)
          bad++;
        previous = ch[i];
      }
    }
    CHECK(bad == 0);
  });
}

// The position at another speed than the data's, resampled: each tick is close
// to where the last one ended, and what plays has to stay close to the
// position all the same.
TEST_CASE("the HDF5 Audio Reader resampling follows the position at any speed", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    const double in_rate = rate * 0.91875; // 44.1 kHz at 48
    e.gui(3, float(in_rate));
    e.gui(1, std::string("/ramp"));
    e.gui(2, 0.5f);
    e.gui(0, fx.path);

    constexpr int frames = 64;
    REQUIRE(e.tick_until(
        [&] {
      const auto& out = e.audio().get();
      return !out.empty() && out[0][frames - 1] != 0.;
        },
        frames));
    REQUIRE(e.object().resampler);

    const double n_in = frames * in_rate / rate;
    for(const double speed : {0.8, 1., 1.2})
    {
      INFO("speed " << speed);
      e.port(2, 0.f);
      e.tick(frames);
      double worst = 0.;
      int restarts = 0;
      double previous = -1.;
      const int ticks = int(0.95 * signal_length / (n_in * speed));
      for(int k = 0; k < ticks; k++)
      {
        const double start = k * n_in * speed;
        e.port(2, float(start / (signal_length - n_in)));
        e.tick(frames);
        const auto& ch = e.audio().get()[0];
        if(k < 20)
        {
          previous = -1.;
          continue;
        }
        worst = std::max(worst, std::abs(ch[0] * signal_length - start));
        for(int i = 0; i < frames; i++)
        {
          if(previous >= 0.
             && std::abs(ch[i] - previous - in_rate / rate / signal_length) * signal_length > 0.1)
          {
            restarts++;
            break;
          }
          previous = ch[i];
        }
        previous = ch[frames - 1];
      }
      // About 20 ms, and the filter's overshoot where it goes back to it
      CHECK(worst < in_rate * 0.035);
      // At its own speed, without a break
      if(speed == 1.)
        CHECK(restarts == 0);
    }
  });
}

TEST_CASE("the HDF5 Audio Reader plays a dataset larger than its budget in windows", "[addons][hdf5][execution]")
{
  const Fixture fx;
  // 1024 samples
  const budget b{8192};
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    e.gui(3, float(rate));
    e.gui(1, std::string("/signal"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);

    constexpr int frames = 64;
    const auto plays_from = [&](int start) {
      const auto& out = e.audio().get();
      if(out.empty())
        return false;
      for(int i = 0; i < frames; i++)
        if(out[0][i] != signal_at(start + i))
          return false;
      return true;
    };
    REQUIRE(e.tick_until([&] { return plays_from(0); }, frames));
    REQUIRE(e.object().rows);
    CHECK(e.object().rows->count == 1024);

    int hdf5_calls = 0;
    for(int k = 0; k < (signal_length - frames) / frames; k++)
    {
      const float pos = float(k * frames) / float(signal_length - frames);
      const int start = std::clamp(int(pos * (signal_length - frames)), 0, signal_length - frames);
      e.port(2, pos);
      e.tick(frames);
      hdf5_calls += e.hdf5_calls;
      if(!plays_from(start))
      {
        FAIL_CHECK("block at " << start);
        break;
      }
      e.settle([&] { return e.object().window_requested; });
    }
    CHECK(e.object().missed == 0);
    CHECK(hdf5_calls == 0);
  });
}

// HDF5 Audio Reader inlets: HDF5 file, Path, Position, Input Sample Rate,
// Channels, Loop Duration
TEST_CASE("the HDF5 Audio Reader repeats a loop shorter than the block", "[addons][hdf5][execution]")
{
  const Fixture fx;
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    e.gui(3, float(rate));
    e.gui(4, 2);
    e.gui(5, 32);
    e.gui(1, std::string("/stereo"));
    // Starts at frame 16 of the loop
    e.gui(2, 0.5f);
    e.gui(0, fx.path);

    constexpr int loop = 32;
    constexpr int phase = 16;
    const auto plays = [&](int offset, int frames) {
      const auto& out = e.audio().get();
      if(out.size() != 2)
        return false;
      for(int c = 0; c < 2; c++)
        for(int i = 0; i < frames; i++)
        {
          const double v = signal_at((phase + i) % loop);
          if(out[c][offset + i] != (c == 0 ? v : -v))
          {
            UNSCOPED_INFO("channel " << c << " frame " << i << ": " << out[c][offset + i]);
            return false;
          }
        }
      return true;
    };
    // The frames up to the first wrap
    REQUIRE(e.tick_until([&] { return plays(0, loop - phase); }, 512));

    for(int frames : {512, 500, 33, 31, 1000})
    {
      INFO(frames << " frames");
      e.tick(frames);
      CHECK(plays(0, frames));
      CHECK(e.allocations == 0);
      CHECK(e.hdf5_calls == 0);
    }

    // The second part of a period split at frame 100
    e.tick(412, 100);
    CHECK(plays(100, 412));
  });
}

TEST_CASE("the HDF5 Audio Reader asks again for a window it could not read", "[addons][hdf5][execution]")
{
  const Fixture fx;
  // 1024 samples
  const budget b{8192};
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    e.gui(3, float(rate));
    e.gui(1, std::string("/signal"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);

    constexpr int frames = 64;
    const auto plays_from = [&](int start) {
      const auto& out = e.audio().get();
      if(out.empty())
        return false;
      for(int i = 0; i < frames; i++)
        if(out[0][i] != signal_at(start + i))
          return false;
      return true;
    };
    REQUIRE(e.tick_until([&] { return plays_from(0); }, frames));

    // The file is away for a moment when the middle of the signal is asked for
    const auto path = QString::fromStdString(fx.path);
    REQUIRE(QFile::rename(path, path + ".away"));
    const float pos = 0.5f;
    const int start = int(pos * (signal_length - frames));
    e.gui(2, pos);
    e.tick(frames);
    CHECK_FALSE(plays_from(start));
    e.settle([&] { return e.object().window_requested; });
    CHECK_FALSE(e.object().rows->contains(start));
    REQUIRE(QFile::rename(path + ".away", path));

    // Back: played again, without another file or path
    CHECK(e.tick_until([&] { return plays_from(start); }, frames));
  });
}

TEST_CASE("the HDF5 Reader asks again for a window it could not read", "[addons][hdf5][execution]")
{
  const Fixture fx;
  // 100 rows of 2 floats
  const budget b{800};
  with<DataReader::HDF5_Reader1D>(reader_uuid, [&](auto& e) {
    e.gui(1, std::string("/rows"));
    e.gui(2, 0.f);
    e.gui(0, fx.path);
    REQUIRE(e.tick_until([&] { return e.value() == ossia::value{ossia::vec2f{0.f, 0.f}}; }));

    const auto path = QString::fromStdString(fx.path);
    REQUIRE(QFile::rename(path, path + ".away"));
    const ossia::value expected{ossia::vec2f{550.f, -550.f}};
    e.gui(2, 0.5505f);
    e.tick();
    CHECK_FALSE(e.value() == expected);
    e.settle([&] { return e.object().window_requested; });
    CHECK_FALSE(e.object().rows->contains(550));
    REQUIRE(QFile::rename(path + ".away", path));

    CHECK(e.tick_until([&] { return e.value() == expected; }));
  });
}

TEST_CASE("a change of HDF5 file or path does not allocate where execution applies it", "[addons][hdf5][execution]")
{
  const Fixture fx;
  // Another file, with a name longer than a short string holds
  const QString other = fx.dir.filePath("another-file-with-a-rather-long-name.h5");
  REQUIRE(QFile::copy(QString::fromStdString(fx.path), other));
  with<DataReader::HDF5_AudioReader>(audio_uuid, [&](auto& e) {
    const double rate = e.plug.context().execState->sampleRate;
    e.gui(3, float(rate));
    e.gui(1, std::string("/signal"));
    e.gui(0, fx.path);
    REQUIRE(e.tick_until([&] { return e.object().rows != nullptr; }));

    struct change
    {
      int inlet;
      ossia::value value;
      std::string file, dataset;
    };
    const std::vector<change> changes{
        {1, std::string("/ramp"), fx.path, "/ramp"},
        {0, other.toStdString(), other.toStdString(), "/ramp"},
        {1, std::string("/signal"), other.toStdString(), "/signal"},
        {0, fx.path, fx.path, "/signal"}};
    for(const auto& c : changes)
    {
      INFO(c.file << " " << c.dataset);
      e.control(c.inlet).setValue(c.value);
      const auto generation = e.object().generation;
      int allocations{};
      {
        // The execution queue is applied on the audio thread
        ossia::set_thread_pinned(ossia::thread_type::Audio, 0);
        alloc_counter::scope allocs;
        score::test::run_exec(e.plug);
        allocations = allocs.allocations();
        ossia::set_thread_pinned(ossia::thread_type::Ui, 0);
      }
      CHECK(e.object().generation == generation + 1);
      CHECK(allocations == 0);
      CHECK(e.tick_until([&] {
        const auto& rows = e.object().rows;
        return rows && rows->source->filename == c.file && rows->source->dataset == c.dataset;
      }));
    }
  });
}

namespace
{
//! The worker binding of score, with its results applied on this thread, as
//! the render thread applies them before it runs the object.
struct test_results
{
  std::mutex mutex;
  std::vector<std::function<void()>> queue;
  std::atomic_int inflight{};

  //! Waits for the jobs in flight and applies their results, until none is left
  void settle()
  {
    for(int k = 0; k < 10000; k++)
    {
      std::vector<std::function<void()>> res;
      {
        std::lock_guard l{mutex};
        res.swap(queue);
      }
      for(auto& r : res)
        r();
      if(res.empty() && inflight == 0)
      {
        std::lock_guard l{mutex};
        if(queue.empty())
          return;
      }
      QThread::msleep(1);
    }
  }
};

struct test_delivery
{
  test_results* results{};
  struct job
  {
    test_results* results{};
    explicit job(test_results* r)
        : results{r}
    {
      results->inflight++;
    }
    job(job&& other) noexcept
        : results{std::exchange(other.results, nullptr)}
    {
    }
    job& operator=(job&&) = delete;
    ~job()
    {
      if(results)
        results->inflight--;
    }
    template <typename F>
    void operator()(F&& apply)
    {
      std::lock_guard l{results->mutex};
      results->queue.emplace_back(std::forward<F>(apply));
    }
  };
  job begin() const { return job{results}; }
};
}

TEST_CASE("the HDF5 Texture Reader shows frames read on its worker", "[addons][hdf5][gpu]")
{
  const Fixture fx;
  test_results results;
  using reader = DataReader::HDF5_TextureReader;
  auto obj = std::make_shared<reader>();
  oscr::bind_worker(*obj, std::weak_ptr{obj}, test_delivery{&results});

  const auto run = [&] {
    h5count::scope h5;
    int allocations{};
    {
      alloc_counter::scope allocs;
      (*obj)();
      allocations = allocs.allocations();
    }
    return std::pair{allocations, h5.count()};
  };
  const auto shows = [&](int fr) {
    const auto& t = obj->outputs.image.texture;
    if(!t.bytes || t.width != Fixture::width || t.height != Fixture::height)
      return false;
    for(int y = 0; y < Fixture::height; y++)
      for(int x = 0; x < Fixture::width; x++)
      {
        const unsigned char* p = t.bytes + (y * Fixture::width + x) * 4;
        for(int c = 0; c < 3; c++)
          if(p[c] != Fixture::pixel(fr, y, x, c))
            return false;
        if(p[3] != 255)
          return false;
      }
    return true;
  };

  obj->inputs.h5.file.filename = fx.path;
  obj->inputs.h5.file.bytes = "hdf5";
  obj->inputs.h5.update(*obj);
  obj->inputs.accessor.value = "/frames";
  obj->inputs.accessor.update(*obj);
  results.settle();
  REQUIRE(obj->source);

  // Frame 4 of 10
  obj->inputs.percent.value = 0.5f;
  run();
  results.settle();
  auto [allocations, h5] = run();
  CHECK(h5 == 0);
  CHECK(shows(4));
  CHECK(obj->shown->index == 4);

  // Nothing new to show: nothing to do
  for(int i = 0; i < 10; i++)
  {
    std::tie(allocations, h5) = run();
    CHECK(allocations == 0);
    CHECK(h5 == 0);
    CHECK(shows(4));
  }

  // Forward: the next frame was read ahead, and is shown at once
  results.settle();
  for(int fr = 5; fr < Fixture::frame_count; fr++)
  {
    INFO("frame " << fr);
    obj->inputs.percent.value = float(fr) / (Fixture::frame_count - 1) + 0.01f;
    std::tie(allocations, h5) = run();
    CHECK(h5 == 0);
    CHECK(shows(fr));
    results.settle();
  }

  // Frames HDF5 does not convert to numbers: the last frame stays
  obj->inputs.accessor.value = "/textframes";
  obj->inputs.accessor.update(*obj);
  results.settle();
  CHECK(obj->source);
  for(int i = 0; i < 3; i++)
  {
    std::tie(allocations, h5) = run();
    CHECK(h5 == 0);
    results.settle();
  }
  CHECK(obj->failed >= 0);
  CHECK(shows(Fixture::frame_count - 1));

  // Nor one of two dimensions, nor an empty one
  for(auto path : {"/rows", "/empty"})
  {
    obj->inputs.accessor.value = path;
    obj->inputs.accessor.update(*obj);
    results.settle();
    run();
    CHECK_FALSE(obj->source);
  }
}
