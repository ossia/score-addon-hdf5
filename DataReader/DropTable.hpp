#pragma once
#include <Process/Drop/ProcessDropHandler.hpp>

#include <DataReader/Table.hpp>

#include <vector>

namespace DataReader
{
//! One automation per column, normalized to [0, 1] with the column's min and
//! max as the automation's range. Shared by the file formats that are tables.
//! Normalizes `table` in place.
void dropTable(std::vector<Process::ProcessDropHandler::ProcessDrop>& vec, Table& table);
}
