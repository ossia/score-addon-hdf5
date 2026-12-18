#pragma once

#include <ossia/network/value/value.hpp>

#include <DataReader/HDF5Ports.hpp>
#include <halp/audio.hpp>
#include <halp/controls.hpp>
#include <halp/meta.hpp>

#include <functional>
#include <variant>

namespace DataReader
{
struct HDF5_Reader1D : public HDF5ObjectBase
{
  halp_meta(name, "HDF5 Reader")
  halp_meta(category, "Control/Files")
  halp_meta(c_name, "HDF5_Reader1D")
  halp_meta(author, "Jean-Michaël Celerier, Société des Arts Technologiques")
  halp_meta(description, "Read time series from an HDF5 file")
  halp_meta(manual_url, "https://ossia.io/score-docs/processes/hdf5.html#1d-reader")
  halp_meta(uuid, "9b799392-6ec5-4255-b2b9-02c087722f68")
  struct
  {
    HDF5FilePort h5;
    HDF5AccessorPort accessor;

    halp::hslider_f32<"Percentage"> percent;
  } inputs;

  struct
  {
    halp::val_port<"Out", ossia::value> out;
  } outputs;

  using rows_type = HDF5Rows<float>;

  //! The rows around `row`, when the dataset is larger than the budget
  struct read_window
  {
    HDF5SourcePtr source;
    std::size_t row{};
  };
  using message = std::variant<HDF5Open, HDF5Retire, read_window>;

  struct worker_t
  {
    std::function<void(message)> request;
    static std::function<void(HDF5_Reader1D&)> work(message&& m);
  } worker;

  //! The rows in memory: the dataset, or a window of it
  std::shared_ptr<const rows_type> rows;
  //! A window was asked for and has not arrived yet
  bool window_requested{};
  //! Frames to play before a window is asked for again after a failed read
  int64_t retry_wait{};
  //! Ticks whose row was not in memory
  int64_t missed{};

  //! On the processing thread, from the worker's result
  void install(std::shared_ptr<const rows_type> r);
  //! The window asked for could not be read: asked again after a while
  void window_failed() noexcept;

  using tick = halp::tick_musical;
  void operator()(tick frames);
};
}
