// The HDF5 objects with their worker run by the test, in the order it chooses:
// what a tick does while a window or a frame is being read, and results that
// arrive late or for a dataset opened since. Where the compiler has them, the
// objects are built with UBSan's pointer-overflow and float-cast-overflow
// checks trapping (CMakeLists.txt): undefined arithmetic ends the test.

#include <DataReader/HDF5Audio.hpp>
#include <DataReader/HDF5Texture.hpp>
#include <catch2/catch_test_macros.hpp>
#include <highfive/highfive.hpp>

#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <string>
#include <variant>
#include <vector>

namespace
{
constexpr int signal_length = 48000;
double sample(int i, int c = 0)
{
  return c == 0 ? i + 0.25 : -(i + 0.25);
}

//! Missing data and infinities in the images
constexpr float nan_v = std::numeric_limits<float>::quiet_NaN();
constexpr float inf_v = std::numeric_limits<float>::infinity();

struct file
{
  QTemporaryDir dir;
  std::string path = dir.filePath("objects.h5").toStdString();

  file()
  {
    REQUIRE(dir.isValid());
    HighFive::File f{path, HighFive::File::Truncate};
    std::vector<double> mono(signal_length);
    std::vector<std::vector<double>> stereo(signal_length, std::vector<double>(2));
    for(int i = 0; i < signal_length; i++)
    {
      mono[i] = sample(i);
      stereo[i] = {sample(i, 0), sample(i, 1)};
    }
    f.createDataSet("/signal", mono);
    f.createDataSet("/stereo", stereo);

    // Missing data (NaN) and infinities in a floating-point image
    using frame_t = std::vector<std::vector<std::vector<float>>>;
    const frame_t first{
        {{nan_v, 0.5f, 1.f, nan_v}, {inf_v, -inf_v, 2.f, -1.f}},
        {{0.f, 0.25f, 0.75f, 1.f}, {nan_v, nan_v, nan_v, nan_v}}};
    const frame_t gray{{{0.5f, 0.5f, 0.5f, 1.f}, {0.5f, 0.5f, 0.5f, 1.f}},
                       {{0.5f, 0.5f, 0.5f, 1.f}, {0.5f, 0.5f, 0.5f, 1.f}}};
    f.createDataSet("/img", std::vector<frame_t>{first, gray, gray});
    const frame_t dark{{{0.25f, 0.25f, 0.25f, 1.f}, {0.25f, 0.25f, 0.25f, 1.f}},
                       {{0.25f, 0.25f, 0.25f, 1.f}, {0.25f, 0.25f, 0.25f, 1.f}}};
    f.createDataSet("/gray", std::vector<frame_t>{gray, gray, gray});
    f.createDataSet("/dark", std::vector<frame_t>{dark, dark, dark});
  }
};

struct budget
{
  explicit budget(std::size_t b) { DataReader::setHDF5MemoryBudget(b); }
  ~budget() { DataReader::setHDF5MemoryBudget(256 * 1024 * 1024); }
};

//! The object's requests, kept until the test runs them on this thread and
//! applies their result, as the binding would on the processing thread.
template <typename T>
struct manual_worker
{
  T& obj;
  std::deque<typename T::message> pending;

  explicit manual_worker(T& o)
      : obj{o}
  {
    obj.worker.request = [this](typename T::message m) { pending.push_back(std::move(m)); };
  }
  manual_worker(const manual_worker&) = delete;
  manual_worker& operator=(const manual_worker&) = delete;
  ~manual_worker() { obj.worker.request = {}; }

  void run(std::size_t i = 0)
  {
    REQUIRE(i < pending.size());
    auto m = std::move(pending[i]);
    pending.erase(pending.begin() + i);
    if(auto res = T::worker_t::work(std::move(m)))
      res(obj);
  }
  void run_all()
  {
    while(!pending.empty())
      run();
  }
};

template <typename T>
void open(T& obj, manual_worker<T>& w, const std::string& path, const char* dataset)
{
  obj.inputs.h5.file.filename = path;
  obj.inputs.accessor.value = dataset;
  obj.reload();
  w.run_all();
}

struct audio_out
{
  std::vector<std::vector<double>> channels;
  std::vector<double*> ptrs;

  audio_out(DataReader::HDF5_AudioReader& obj, int n, int frames)
      : channels(n, std::vector<double>(frames, -1.))
  {
    for(auto& c : channels)
      ptrs.push_back(c.data());
    obj.inputs.channels.value = n;
    obj.outputs.audio.samples = ptrs.data();
    obj.outputs.audio.channels = n;
  }

  //! Frames [0, frames) are those of the signal from `start`, silent where
  //! `silent` says
  template <typename Silent>
  bool plays(int start, int frames, Silent&& silent) const
  {
    for(std::size_t c = 0; c < channels.size(); c++)
      for(int i = 0; i < frames; i++)
      {
        const double expected = silent(start + i) ? 0. : sample(start + i, int(c));
        if(channels[c][i] != expected)
        {
          UNSCOPED_INFO("channel " << c << " frame " << i << ": " << channels[c][i]
                                   << " instead of " << expected);
          return false;
        }
      }
    return true;
  }
  bool plays(int start, int frames) const
  {
    return plays(start, frames, [](int) { return false; });
  }
  bool silent(int frames) const
  {
    return plays(0, frames, [](int) { return true; });
  }
};

halp::tick_musical ticks(int frames)
{
  halp::tick_musical t;
  t.frames = frames;
  return t;
}

//! The position that starts a block of `frames` at `start`
float at(int start, int frames)
{
  return float((start + 0.5) / (signal_length - frames));
}
}

TEST_CASE("HDF5 Audio Reader: frames away from the window in memory are silent", "[addons][hdf5]")
{
  using DataReader::HDF5_AudioReader;
  const file fx;
  constexpr int frames = 64;
  // 1024 frames of one channel, 512 of two
  const budget b{8192};
  HDF5_AudioReader obj;
  manual_worker w{obj};
  obj.prepare(halp::setup{.output_channels = 1, .frames = frames, .rate = 48000.});
  obj.inputs.input_samplerate.value = 48000.f;

  SECTION("played directly, forward then back, before the window is read")
  {
    audio_out out{obj, 1, frames};
    open(obj, w, fx.path, "/signal");
    REQUIRE(obj.rows);
    REQUIRE(obj.rows->first == 0);
    REQUIRE(obj.rows->count == 1024);

    // Far past the window: silence while it is read
    obj.inputs.percent.value = at(40000, frames);
    obj(ticks(frames));
    CHECK(out.silent(frames));
    CHECK(obj.window_requested);
    w.run_all();
    REQUIRE(obj.rows->contains(40000));
    obj(ticks(frames));
    CHECK(out.plays(40000, frames));

    // Back to the start, far before the window
    obj.inputs.percent.value = at(0, frames);
    obj(ticks(frames));
    CHECK(out.silent(frames));
    w.run_all();
    REQUIRE(obj.rows->contains(0));
    obj(ticks(frames));
    CHECK(out.plays(0, frames));
  }

  SECTION("two channels, up to the end of the window and across it")
  {
    audio_out out{obj, 2, frames};
    open(obj, w, fx.path, "/stereo");
    REQUIRE(obj.rows);
    REQUIRE(obj.rows->first == 0);
    REQUIRE(obj.rows->count == 512);

    // The last frame played is the last of the window
    obj.inputs.percent.value = at(512 - frames, frames);
    obj(ticks(frames));
    CHECK(out.plays(512 - frames, frames));

    // Half in it, half after it
    obj.inputs.percent.value = at(512 - frames / 2, frames);
    obj(ticks(frames));
    CHECK(out.plays(512 - frames / 2, frames, [](int f) { return f >= 512; }));
  }

  SECTION("resampled, back to the start before the window is read")
  {
    audio_out out{obj, 1, frames};
    obj.inputs.input_samplerate.value = 96000.f;
    open(obj, w, fx.path, "/signal");
    REQUIRE(obj.rows);
    obj(ticks(frames));
    w.run_all();
    REQUIRE(obj.resampler);

    obj.inputs.percent.value = at(40000, 2 * frames);
    obj(ticks(frames));
    w.run_all();
    REQUIRE(obj.rows->first > 30000);

    obj.inputs.percent.value = at(0, 2 * frames);
    obj(ticks(frames));
    for(double v : out.channels[0])
      CHECK(std::isfinite(v));
    CHECK(obj.window_requested);
  }
}

TEST_CASE("HDF5 Audio Reader: changes faster than the worker opens files", "[addons][hdf5]")
{
  using DataReader::HDF5_AudioReader;
  const file fx;
  HDF5_AudioReader obj;
  manual_worker w{obj};
  obj.prepare(halp::setup{.output_channels = 1, .frames = 64, .rate = 48000.});
  obj.inputs.input_samplerate.value = 48000.f;
  audio_out out{obj, 1, 64};

  const auto opens = [&] {
    return std::count_if(w.pending.begin(), w.pending.end(), [](const auto& m) {
      return std::holds_alternative<DataReader::HDF5Open>(m);
    });
  };
  // Three changes, none opened yet: the third waits for a request to be done
  obj.inputs.h5.file.filename = fx.path;
  for(const char* dataset : {"/signal", "/stereo", "/signal"})
  {
    obj.inputs.accessor.value = dataset;
    obj.reload();
  }
  CHECK(opens() == 2);
  CHECK(obj.reload_pending);
  obj(ticks(64));
  CHECK(opens() == 2);

  // A request done: the next tick asks for the last one
  w.run();
  obj(ticks(64));
  CHECK_FALSE(obj.reload_pending);
  CHECK(opens() == 2);
  w.run_all();
  REQUIRE(obj.rows);
  CHECK(obj.rows->source->dataset == "/signal");
  CHECK(obj.rows->source->generation == obj.generation);
  obj(ticks(64));
  CHECK(out.plays(0, 64));
}

TEST_CASE("HDF5 Texture Reader: missing data and infinities in a float image", "[addons][hdf5][gpu]")
{
  using DataReader::HDF5_TextureReader;
  const file fx;
  HDF5_TextureReader obj;
  manual_worker w{obj};
  open(obj, w, fx.path, "/img");
  REQUIRE(obj.source);

  obj.inputs.percent.value = 0.f;
  obj();
  w.run_all();
  obj();
  REQUIRE(obj.shown);
  REQUIRE(obj.shown->index == 0);

  const auto& t = obj.outputs.image.texture;
  REQUIRE(t.bytes);
  REQUIRE(t.width == 2);
  REQUIRE(t.height == 2);
  // Not a number: 0. Infinities: the ends.
  const std::vector<int> expected{0,   127, 255, 0,   255, 0,   255, 0,
                                  0,   63,  191, 255, 0,   0,   0,   0};
  std::vector<int> bytes(t.bytes, t.bytes + 16);
  CHECK(bytes == expected);
}

TEST_CASE("HDF5 Texture Reader: frames of the dataset before a reload come back late", "[addons][hdf5][gpu]")
{
  using DataReader::HDF5_TextureReader;
  const file fx;
  HDF5_TextureReader obj;
  manual_worker w{obj};
  open(obj, w, fx.path, "/gray");
  REQUIRE(obj.source);
  const auto first = obj.source;

  // Frames 0 and 1 of /gray asked for, still being read...
  obj.inputs.percent.value = 0.f;
  obj();
  REQUIRE(w.pending.size() == 2);

  // ... when /dark is opened, and its frames 0 and 1 asked for
  obj.inputs.accessor.value = "/dark";
  obj.reload();
  w.run(2);
  REQUIRE(obj.source);
  REQUIRE(obj.source != first);
  obj();

  const auto reads_of = [&](int64_t index) {
    int n = 0;
    for(auto& m : w.pending)
      if(auto* r = std::get_if<HDF5_TextureReader::read_frame>(&m))
        if(r->index == index && r->target->source == obj.source)
          n++;
    return n;
  };
  REQUIRE(reads_of(0) == 1);
  REQUIRE(reads_of(1) == 1);

  // /gray's frames arrive, in reverse order: the reads of /dark are still
  // under way, and are not asked for again
  w.run(1);
  w.run(0);
  obj();
  CHECK(reads_of(0) == 1);
  CHECK(reads_of(1) == 1);
  CHECK(obj.reading.size() == 2);

  w.run_all();
  obj();
  REQUIRE(obj.shown);
  CHECK(obj.shown->source == obj.source);
  CHECK(obj.shown->index == 0);
  CHECK(obj.outputs.image.texture.bytes[0] == 63);
  CHECK(obj.free_frames.size() + obj.ready_frames.size() + 1 == HDF5_TextureReader::pool_size);
}
