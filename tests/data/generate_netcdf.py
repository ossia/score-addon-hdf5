#!/usr/bin/env python3
"""Writes the NetCDF fixtures of NetCDFReaderTest.cpp.

Needs netCDF4 and numpy (tested with netCDF4 1.7.5, libnetcdf 4.10.1):
    python3 generate_netcdf.py [output dir, default: this script's directory]

weather.nc (NetCDF-4), dimensions time = 6, station = 3, level = 2:
  time(time)          double, "hours since 2024-01-01 00:00:00", standard
                      calendar: 0, 1, 2, 3, 4, 5
  station(station)    int: 101, 102, 103
  temp(time)          short, scale_factor 0.01, add_offset 20, _FillValue
                      -32767, valid_range [-1000, 1000] (packed), "degC":
                      raw 0, 100, fill, 250, 500, 30000
                      -> 20, 21, NaN, 22.5, 25, NaN (out of range)
  wind(time, station) float, "m/s", missing_value -999, valid_min 0:
                      row r = [r, r + 0.5, -999], row 4 col 1 = -3 (invalid)
  count(time)         int, no attribute: 10 * r
  field(time, station, level)  3 dimensions: not a table
  /sub/pressure(time) double, "hPa", in a group
noleap.nc: time(time) "days since 2000-01-01", calendar "noleap"; v(time).
epoch.nc: t(t) int64 "seconds since 1970-01-01T00:00:00Z"; v(t) float.
classic.nc: the same as noleap.nc, NetCDF-3 classic format.

deflate.nc is not written here but by the netCDF library's own ncgen, from
deflate.cdl (compressed variables: wind with shuffle and deflate 5, count with
deflate 9; the values of weather.nc's without missing ones):
    ncgen -k nc4 -o deflate.nc deflate.cdl
"""
import os
import sys

import numpy as np
from netCDF4 import Dataset


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    os.makedirs(out, exist_ok=True)

    with Dataset(os.path.join(out, "weather.nc"), "w", format="NETCDF4") as d:
        d.createDimension("time", 6)
        d.createDimension("station", 3)
        d.createDimension("level", 2)
        t = d.createVariable("time", "f8", ("time",))
        t.units = "hours since 2024-01-01 00:00:00"
        t.calendar = "standard"
        t[:] = np.arange(6, dtype="f8")
        s = d.createVariable("station", "i4", ("station",))
        s[:] = [101, 102, 103]

        temp = d.createVariable("temp", "i2", ("time",), fill_value=-32767)
        temp.set_auto_maskandscale(False)
        temp.scale_factor = np.float32(0.01)
        temp.add_offset = np.float32(20)
        temp.valid_range = np.array([-1000, 1000], dtype="i2")
        temp.units = "degC"
        temp[:] = np.array([0, 100, -32767, 250, 500, 30000], dtype="i2")

        wind = d.createVariable("wind", "f4", ("time", "station"))
        wind.set_auto_maskandscale(False)
        wind.units = "m/s"
        wind.missing_value = np.float32(-999)
        wind.valid_min = np.float32(0)
        w = np.array([[r, r + 0.5, -999] for r in range(6)], dtype="f4")
        w[4, 1] = -3
        wind[:] = w

        c = d.createVariable("count", "i4", ("time",))
        c[:] = np.arange(6, dtype="i4") * 10

        f = d.createVariable("field", "f4", ("time", "station", "level"))
        f[:] = np.zeros((6, 3, 2), dtype="f4")

        g = d.createGroup("sub")
        p = g.createVariable("pressure", "f8", ("time",))
        p.units = "hPa"
        p[:] = np.linspace(1000, 1005, 6)

    for name, fmt in (("noleap.nc", "NETCDF4"), ("classic.nc", "NETCDF3_CLASSIC")):
        with Dataset(os.path.join(out, name), "w", format=fmt) as d:
            d.createDimension("time", 3)
            t = d.createVariable("time", "f8", ("time",))
            t.units = "days since 2000-01-01"
            t.calendar = "noleap"
            t[:] = [0, 31, 59]
            v = d.createVariable("v", "f4", ("time",))
            v[:] = [1, 2, 3]

    with Dataset(os.path.join(out, "epoch.nc"), "w", format="NETCDF4") as d:
        d.createDimension("t", None)
        t = d.createVariable("t", "i8", ("t",))
        t.units = "seconds since 1970-01-01T00:00:00Z"
        v = d.createVariable("v", "f4", ("t",))
        t[:] = np.array([1_700_000_000, 1_700_000_010, 1_700_000_020], dtype="i8")
        v[:] = [0.5, 1.5, 2.5]


if __name__ == "__main__":
    main()
