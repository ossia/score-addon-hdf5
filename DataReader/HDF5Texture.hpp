#pragma once

#include <ossia/detail/small_vector.hpp>

#include <DataReader/HDF5Ports.hpp>
#include <halp/controls.hpp>
#include <halp/meta.hpp>
#include <halp/texture.hpp>

#include <functional>
#include <variant>

namespace DataReader
{
struct HDF5_TextureReader : public HDF5ObjectBase
{
  halp_meta(name, "HDF5 Texture Reader")
  halp_meta(c_name, "HDF5_TextureReader")
  halp_meta(category, "Visuals/Textures")
  halp_meta(author, "Jean-Michaël Celerier, Société des Arts Technologiques")
  halp_meta(description, "Read a texture from an HDF5 file")
  halp_meta(manual_url, "https://ossia.io/score-docs/processes/hdf5.html#texture-reader")
  halp_meta(uuid, "fe2c547b-f53a-41d2-81a4-91a602a45488")

  struct
  {
    HDF5FilePort h5;
    HDF5AccessorPort accessor;
    halp::hslider_f32<"Percentage"> percent;
  } inputs;

  struct
  {
    struct
    {
      halp_meta(name, "Out");
      halp::rgba_texture texture{};
    } image;
  } outputs;

  //! One frame of the dataset ([frames, height, width, 3 or 4] of 0 to 1),
  //! in the pixels of the texture. The worker fills it while the render
  //! thread does not look at it.
  struct frame
  {
    HDF5SourcePtr source;
    //! -1: not read, or not readable
    int64_t index{-1};
    int width{};
    int height{};
    halp::rgba_texture::uninitialized_bytes bytes;
    //! What HDF5 reads, before it is converted
    std::vector<float> values;
  };
  using frame_ptr = std::shared_ptr<frame>;

  //! Frames the worker makes when it opens a dataset: the one shown, the one
  //! read ahead, and two being read.
  static constexpr int pool_size = 4;

  //! The dataset, with the frames to read it into
  struct opened
  {
    HDF5SourcePtr source;
    std::array<frame_ptr, pool_size> frames;
  };

  struct read_frame
  {
    frame_ptr target;
    int64_t index{};
  };
  using message = std::variant<HDF5Open, HDF5Retire, read_frame>;

  struct worker_t
  {
    std::function<void(message)> request;
    SCORE_ADDON_HDF5_TEST_EXPORT static std::function<void(HDF5_TextureReader&)>
    work(message&& m);
  } worker;

  // Note that as soon as we use textures,
  // we run at frame rate (e.g. 60hz) instead of audio buffer rate
  // (e.g. maybe 1000hz if you have a decent enough soundcard).
  SCORE_ADDON_HDF5_TEST_EXPORT void operator()();

  void install(opened o);
  void frame_read(frame_ptr f, int64_t index);

  HDF5SourcePtr source;
  frame_ptr shown;
  ossia::small_vector<frame_ptr, pool_size> free_frames;
  ossia::small_vector<frame_ptr, pool_size> ready_frames;
  ossia::small_vector<int64_t, pool_size> reading;
  //! A frame that could not be read is not asked for again
  int64_t failed{-1};
  int64_t last_wanted{-1};
  int direction{1};

private:
  bool request(int64_t index);
  void release(frame_ptr& f);
};
}
