#pragma once
#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <cstdint>
#include <cstring>
#include <vector>

namespace DataReader
{
/**
 * @brief The groups between the root of a file and the one being listed.
 *
 * Links, hard ones included, can make a group its own descendant: such a
 * group is not entered again, or two of them would list 2^depth times the
 * same datasets. A group reached by several paths that do not loop is listed
 * by each of them, up to maxGroups in all.
 */
class HDF5GroupPath
{
public:
  static constexpr int maxDepth = 32;
  static constexpr int maxGroups = 1 << 16;

  //! False: not to be listed, and not to be left.
  bool enter(hid_t group)
  {
    if(int(m_path.size()) > maxDepth || m_entered >= maxGroups)
      return false;
    Id id;
    if(!id.read(group))
      return false;
    for(const auto& g : m_path)
      if(g == id)
        return false;
    m_path.push_back(id);
    m_entered++;
    return true;
  }
  void leave() noexcept { m_path.pop_back(); }

private:
  struct Id
  {
    unsigned long file{};
#if H5_VERSION_GE(1, 12, 0)
    H5O_token_t object{};
    bool read(hid_t group) noexcept
    {
      H5O_info2_t info;
      if(H5Oget_info3(group, &info, H5O_INFO_BASIC) < 0)
        return false;
      file = info.fileno;
      object = info.token;
      return true;
    }
    bool operator==(const Id& o) const noexcept
    {
      return file == o.file && std::memcmp(&object, &o.object, sizeof(object)) == 0;
    }
#else
    haddr_t object{};
    bool read(hid_t group) noexcept
    {
      H5O_info_t info;
      if(H5Oget_info(group, &info) < 0)
        return false;
      file = info.fileno;
      object = info.addr;
      return true;
    }
    bool operator==(const Id& o) const noexcept
    {
      return file == o.file && object == o.object;
    }
#endif
  };

  std::vector<Id> m_path;
  int m_entered{};
};
}
