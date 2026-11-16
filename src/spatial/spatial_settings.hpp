#pragma once

#include "duckdb/common/typedefs.hpp"

namespace duckdb {

class ExtensionLoader;
class ClientContext;

struct SpatialSettings {

	static bool AlwaysXY(ClientContext &context);
	static double RTreeIndexScanRatio(ClientContext &context);
	static idx_t RTreeIndexScanMinRows(ClientContext &context);

	static void Register(ExtensionLoader &loader);
};

} // namespace duckdb
