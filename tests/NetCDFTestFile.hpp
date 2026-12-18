#pragma once
// Writing files laid out as the netCDF library lays out NetCDF-4 files, for
// the tests: HighFive writes the data and its attributes, as UTF-8 text like
// h5py and h5netcdf do; the HDF5 C API the references between them.

#include <DataReader/IncludeH5.hpp>
#include <highfive/highfive.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

namespace DataReader::test
{
//! @p scale, a dataset of one dimension, as the coordinate variable of the
//! first of the @p ndims dimensions of @p var.
inline void attachScale(
    HighFive::File& f, HighFive::DataSet& var, HighFive::DataSet& scale,
    const std::string& scalePath, int ndims)
{
  scale.createAttribute<std::string>("CLASS", std::string("DIMENSION_SCALE"));
  scale.createAttribute<std::string>(
      "NAME", scalePath.substr(scalePath.find_last_of('/') + 1));

  // DIMENSION_LIST: for each dimension of the variable, its scales
  hobj_ref_t ref{};
  REQUIRE(H5Rcreate(&ref, f.getId(), scalePath.c_str(), H5R_OBJECT, -1) >= 0);
  std::vector<hvl_t> lists(std::size_t(ndims), hvl_t{0, nullptr});
  lists[0] = {1, &ref};
  const hid_t type = H5Tvlen_create(H5T_STD_REF_OBJ);
  const hsize_t n = hsize_t(ndims);
  const hid_t space = H5Screate_simple(1, &n, nullptr);
  const hid_t a
      = H5Acreate2(var.getId(), "DIMENSION_LIST", type, space, H5P_DEFAULT, H5P_DEFAULT);
  REQUIRE(a >= 0);
  REQUIRE(H5Awrite(a, type, lists.data()) >= 0);
  H5Aclose(a);
  H5Sclose(space);
  H5Tclose(type);
}
}
