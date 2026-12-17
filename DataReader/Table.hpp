#pragma once
#include <boost/multi_array.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace DataReader
{
//! One title and one column of values per column; a non-finite value is a hole.
struct Table
{
  std::vector<std::string> titles;
  //! [column][row], so that each column is contiguous. The table has
  //! lengths.size() columns, and only the first lengths[c] values of column c
  //! belong to it: columns may differ in length, and the storage may have room
  //! for more rows and columns.
  boost::multi_array<float, 2> values;
  std::vector<std::size_t> lengths;
};
}
