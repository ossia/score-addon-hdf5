#include "score_addon_datareader.hpp"

#include <score/plugins/FactorySetup.hpp>

#include <DataReader/HDF5Reader.hpp>
#include <DataReader/NetCDFReader.hpp>
#include <DataReader/XLSXReader.hpp>

#include <score_plugin_dataset.hpp>

#include <vector>

score_addon_datareader::score_addon_datareader() = default;
score_addon_datareader::~score_addon_datareader() = default;

std::vector<score::InterfaceBase*> score_addon_datareader::factories(
    const score::ApplicationContext& ctx, const score::InterfaceKey& key) const
{
  return instantiate_factories<
      score::ApplicationContext,
      FW<Dataset::Reader, DataReader::XLSXReader, DataReader::HDF5Reader,
         DataReader::NetCDFReader>>(ctx, key);
}

std::vector<score::PluginKey> score_addon_datareader::required() const
{
  return {score_plugin_dataset::static_key()};
}

#include <score/plugins/PluginInstances.hpp>
SCORE_EXPORT_PLUGIN(score_addon_datareader)
