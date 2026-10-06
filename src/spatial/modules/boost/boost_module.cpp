#include "spatial/modules/boost/boost_module.hpp"
#include "spatial/modules/boost/boost_geometry.hpp"
#include "spatial/modules/boost/boost_ops.hpp"
#include "spatial/modules/boost/boost_serde.hpp"
#include "spatial/spatial_types.hpp"
#include "spatial/util/function_builder.hpp"
#include "spatial/util/geometry_predicate_stats.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <cmath>

//======================================================================================================================
// This module replaces the GEOS one. GEOS is LGPL-2.1; Boost.Geometry is BSL-1.0 and already vendored.
//
// Twenty-three functions the GEOS module used to register are NOT registered here. Anyone reaching for one of them
// should find the reason in this list rather than in a "function does not exist" error.
//
// No Boost.Geometry equivalent, and each is a substantial algorithm in its own right:
//
//   ST_MakeValid                GEOS builds it on OverlayNG. bg::correct only fixes ring orientation and closure,
//                               which is a different and much weaker operation.
//   ST_Node                     Needs a noder: segment intersection plus snap-rounding.
//   ST_Polygonize               Needs noding, then ring formation and hole assignment.
//   ST_BuildArea                Sits on top of Polygonize.
//   ST_Snap                     Needs a snapper: moving vertices onto the other geometry's vertices and segments
//                               within the tolerance without collapsing the result.
//   ST_LineMerge                Graph merge over linework. Self-contained, just unwritten.
//   ST_Subdivide                Recursive halving of the extent, clipping each half with bg::intersection.
//                               Self-contained, just unwritten.
//   ST_SimplifyPreserveTopology Douglas-Peucker plus a validity check per candidate removal.
//   ST_ConcaveHull              Delaunay based; Boost.Geometry has no triangulation.
//   ST_ReducePrecision          Snap-rounding without collapsing topology.
//   ST_MaximumInscribedCircle   Branch-and-bound over a distance field.
//   ST_VoronoiDiagram           Boost.Polygon has a Voronoi builder, but on integer coordinates, so it needs
//                               scaling, snapping and clipping to an envelope.
//   ST_MinimumRotatedRectangle  Rotating calipers over bg::convex_hull. Small; just unwritten.
//
// GEOS 3.12's coverage API, which has no counterpart anywhere else:
//
//   ST_CoverageClean, ST_CoverageInvalidEdges(_Agg), ST_CoverageSimplify(_Agg), ST_CoverageUnion(_Agg)
//
// Needs a robust polygon clipper rather than a geometry engine:
//
//   ST_AsMVTGeom                Clipping to a tile box must emit valid polygons. Mapbox wagyu (BSL-1.0) is the
//                               intended route -- it is what ClickHouse uses for the same job. ST_AsMVT itself is
//                               unaffected: it lives in the MVT module and never used GEOS.
//
// Dropped as redundant rather than unimplementable:
//
//   ST_Distance_GEOS, ST_DWithin_GEOS   The sgl module already implements ST_Distance and ST_DWithin over GEOMETRY.
//                                       Keeping a _GEOS-suffixed alias for a build with no GEOS in it would lie.
//======================================================================================================================

namespace duckdb {

namespace {

BoostGeometry Deserialize(const string_t &blob) {
	return BoostSerde::Deserialize(blob.GetData(), blob.GetSize());
}

template <BoostPredicate PRED>
void ExecutePredicate(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, bool>(
	    args.data[0], args.data[1], result, args.size(), [&](const string_t &lhs_blob, const string_t &rhs_blob) {
		    return EvalPredicate(PRED, Deserialize(lhs_blob), Deserialize(rhs_blob));
	    });
}

template <BoostPredicate PRED>
constexpr bool IsSymmetricPredicate() {
	return PRED == BoostPredicate::INTERSECTS || PRED == BoostPredicate::DISJOINT || PRED == BoostPredicate::TOUCHES ||
	       PRED == BoostPredicate::CROSSES || PRED == BoostPredicate::OVERLAPS || PRED == BoostPredicate::EQUALS;
}

template <BoostPredicate PRED, GeometryPredicateBBox PRUNE>
void RegisterPredicate(ExtensionLoader &loader, const char *name, const char *description) {
	FunctionBuilder::RegisterScalar(loader, name, [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom1", LogicalType::GEOMETRY());
			variant.AddParameter("geom2", LogicalType::GEOMETRY());
			variant.SetReturnType(LogicalType::BOOLEAN);

			variant.SetResolveTypes(GeoTypes::PropagateCRS);
			variant.SetBind(BindGeometryPredicateOperands<IsSymmetricPredicate<PRED>()>);
			variant.SetFunction(ExecutePredicate<PRED>);
			variant.SetFilterPrune(GeometryPredicatePruneCallback<PRUNE>);
			variant.CanThrowErrors();
		});

		func.SetDescription(description);
		func.SetTag("ext", "spatial");
		func.SetTag("category", "relation");
	});
}

string_t Serialize(Vector &result, const BoostGeometry &geom) {
	const auto size = BoostSerde::GetRequiredSize(geom);
	auto blob = StringVector::EmptyString(result, size);
	BoostSerde::Serialize(geom, blob.GetDataWriteable(), size);
	blob.Finalize();
	return blob;
}

void RequireValidAreas(const BoostGeometry &geom) {
	for (const auto &part : geom.Parts()) {
		boost::variant2::visit(
		    [](const auto &g) {
			    using G = std::decay_t<decltype(g)>;
			    if constexpr (std::is_same_v<G, BoostPolygon> || std::is_same_v<G, BoostMultiPolygon>) {
				    if (!bg::is_empty(g) && !bg::is_valid(g)) {
					    throw InvalidInputException("Input polygon is not valid (ST_IsValid returns false)");
				    }
			    }
		    },
		    part);
	}
}

BoostGeometry DeserializeOverlayInput(const string_t &blob) {
	auto geom = Deserialize(blob);
	RequireValidAreas(geom);
	return geom;
}

template <BoostOverlay OP>
void ExecuteOverlay(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](const string_t &lhs, const string_t &rhs) {
		    return Serialize(result, Overlay(OP, DeserializeOverlayInput(lhs), DeserializeOverlayInput(rhs)));
	    });
}

template <BoostGeometry (*FUNC)(const BoostGeometry &, const BoostGeometry &)>
void ExecuteBinaryGeometry(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](const string_t &lhs, const string_t &rhs) {
		    return Serialize(result, FUNC(Deserialize(lhs), Deserialize(rhs)));
	    });
}

template <BoostGeometry (*FUNC)(const BoostGeometry &, const BoostGeometry &)>
void ExecuteBinaryGeometryEmptyAsNull(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(),
	    [&](const string_t &lhs, const string_t &rhs) -> optional<string_t> {
		    try {
			    return Serialize(result, FUNC(Deserialize(lhs), Deserialize(rhs)));
		    } catch (const boost::geometry::empty_input_exception &) {
			    return {};
		    }
	    });
}

template <BoostGeometry (*FUNC)(const BoostGeometry &)>
void ExecuteUnaryGeometryKeepEmpty(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](const string_t &blob) {
		const auto geom = Deserialize(blob);
		if (IsEmptyGeometry(geom)) {
			return StringVector::AddStringOrBlob(result, blob);
		}
		return Serialize(result, FUNC(geom));
	});
}

template <BoostGeometry (*FUNC)(const BoostGeometry &)>
void ExecuteUnaryGeometryCollectionAsNull(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(),
	                                           [&](const string_t &blob) -> optional<string_t> {
		                                           const auto geom = Deserialize(blob);
		                                           if (geom.IsCollection()) {
			                                           return {};
		                                           }
		                                           return Serialize(result, FUNC(geom));
	                                           });
}

template <BoostGeometry (*FUNC)(const BoostGeometry &)>
void ExecuteUnaryGeometry(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](const string_t &blob) {
		return Serialize(result, FUNC(Deserialize(blob)));
	});
}

template <bool (*FUNC)(const BoostGeometry &)>
void ExecuteUnaryBool(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(),
	                                       [&](const string_t &blob) { return FUNC(Deserialize(blob)); });
}

void ExecuteBuffer(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, double, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](const string_t &blob, const double distance) {
		    return Serialize(result, Buffer(Deserialize(blob), distance, 8));
	    });
}

void ExecuteBufferSegments(DataChunk &args, ExpressionState &state, Vector &result) {
	TernaryExecutor::Execute<string_t, double, int32_t, string_t>(
	    args.data[0], args.data[1], args.data[2], result, args.size(),
	    [&](const string_t &blob, const double distance, const int32_t segments) {
		    return Serialize(result, Buffer(Deserialize(blob), distance, segments));
	    });
}

void ExecuteSimplify(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, double, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](const string_t &blob, const double tolerance) {
		    return Serialize(result, Simplify(Deserialize(blob), tolerance));
	    });
}

void RegisterBinaryGeometry(ExtensionLoader &loader, const char *name, const scalar_function_t fn,
                            const char *description) {
	FunctionBuilder::RegisterScalar(loader, name, [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom1", LogicalType::GEOMETRY());
			variant.AddParameter("geom2", LogicalType::GEOMETRY());
			variant.SetReturnType(LogicalType::GEOMETRY());
			variant.SetResolveTypes(GeoTypes::PropagateCRS);
			variant.SetFunction(fn);
			variant.CanThrowErrors();
		});
		func.SetDescription(description);
		func.SetTag("ext", "spatial");
		func.SetTag("category", "construction");
	});
}

void RegisterUnaryGeometry(ExtensionLoader &loader, const char *name, const scalar_function_t fn,
                           const char *description) {
	FunctionBuilder::RegisterScalar(loader, name, [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.SetReturnType(LogicalType::GEOMETRY());
			variant.SetResolveTypes(GeoTypes::PropagateCRS);
			variant.SetFunction(fn);
			variant.CanThrowErrors();
		});
		func.SetDescription(description);
		func.SetTag("ext", "spatial");
		func.SetTag("category", "construction");
	});
}

struct BoostAggState {
	BoostGeometry *geom;
};

struct BoostUnaryAggFunction {
	template <class STATE>
	static void Initialize(STATE &state) {
		state.geom = nullptr;
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.geom) {
			return;
		}
		if (!target.geom) {
			target.geom = new BoostGeometry(*source.geom);
			return;
		}
		*target.geom = OP::Merge(*target.geom, *source.geom);
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void Operation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &) {
		auto next = DeserializeOverlayInput(input);
		if (!state.geom) {
			state.geom = new BoostGeometry(std::move(next));
		} else {
			*state.geom = OP::Merge(*state.geom, next);
		}
	}

	template <class INPUT_TYPE, class STATE, class OP>
	static void ConstantOperation(STATE &state, const INPUT_TYPE &input, AggregateUnaryInput &, idx_t) {
		if (!state.geom) {
			state.geom = new BoostGeometry(DeserializeOverlayInput(input));
		}
	}

	template <class T, class STATE>
	static void Finalize(STATE &state, T &target, AggregateFinalizeData &finalize_data) {
		if (!state.geom) {
			finalize_data.ReturnNull();
		} else {
			target = Serialize(finalize_data.result, *state.geom);
		}
	}

	template <class STATE>
	static void Destroy(STATE &state, AggregateInputData &) {
		delete state.geom;
		state.geom = nullptr;
	}

	static bool IgnoreNull() {
		return true;
	}
};

struct ST_Union_Agg_Impl : BoostUnaryAggFunction {
	static BoostGeometry Merge(const BoostGeometry &curr, const BoostGeometry &next) {
		return Overlay(BoostOverlay::UNION, curr, next);
	}
};

struct ST_Intersection_Agg_Impl : BoostUnaryAggFunction {
	static BoostGeometry Merge(const BoostGeometry &curr, const BoostGeometry &next) {
		return Overlay(BoostOverlay::INTERSECTION, curr, next);
	}
};

template <class IMPL>
void RegisterGeometryAggregate(ExtensionLoader &loader, const char *name, const char *description) {
	auto agg = AggregateFunction::UnaryAggregate<BoostAggState, string_t, string_t, IMPL>(LogicalType::GEOMETRY(),
	                                                                                      LogicalType::GEOMETRY());
	agg.SetBindCallback(GeoTypes::PropagateCRS);

	FunctionBuilder::RegisterAggregate(loader, name, [&](AggregateFunctionBuilder &func) {
		func.SetFunction(agg);
		func.CanThrowErrors();
		func.SetDescription(description);
		func.SetTag("ext", "spatial");
		func.SetTag("category", "construction");
	});
}

void RegisterUnaryBool(ExtensionLoader &loader, const char *name, const scalar_function_t fn, const char *description) {
	FunctionBuilder::RegisterScalar(loader, name, [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.SetReturnType(LogicalType::BOOLEAN);
			variant.SetFunction(fn);
			variant.CanThrowErrors();
		});
		func.SetDescription(description);
		func.SetTag("ext", "spatial");
		func.SetTag("category", "property");
	});
}

LogicalType GeometryCellType() {
	return LogicalType::STRUCT({{"sub_geom", LogicalType::INTEGER},
	                            {"col", LogicalType::INTEGER},
	                            {"row", LogicalType::INTEGER},
	                            {"x", LogicalType::DOUBLE},
	                            {"y", LogicalType::DOUBLE}});
}

using BoostBox = bg::model::box<BoostPoint>;

bool TryGetExtent(const BoostSingle &geom, BoostBox &extent) {
	if (boost::variant2::visit([](const auto &g) { return bg::is_empty(g); }, geom)) {
		return false;
	}
	boost::variant2::visit([&](const auto &g) { bg::envelope(g, extent); }, geom);
	return std::isfinite(bg::get<bg::min_corner, 0>(extent)) && std::isfinite(bg::get<bg::min_corner, 1>(extent)) &&
	       std::isfinite(bg::get<bg::max_corner, 0>(extent)) && std::isfinite(bg::get<bg::max_corner, 1>(extent));
}

template <class FN>
void ForEachSubGeometry(const BoostGeometry &geom, FN &&fn) {
	if (geom.IsCollection()) {
		for (const auto &part : geom.Parts()) {
			fn(part);
		}
		return;
	}
	boost::variant2::visit(
	    [&](const auto &g) {
		    using G = std::decay_t<decltype(g)>;
		    if constexpr (std::is_same_v<G, BoostMultiPoint> || std::is_same_v<G, BoostMultiLinestring> ||
		                  std::is_same_v<G, BoostMultiPolygon>) {
			    for (const auto &member : g) {
				    fn(BoostSingle {member});
			    }
		    } else {
			    fn(geom.Single());
		    }
	    },
	    geom.Single());
}

std::pair<int64_t, int64_t> GetCellRange(const double min_offset, const double max_offset, const double size) {
	constexpr auto LIMIT = 2147483648.0;
	const auto start = std::floor(min_offset / size);
	const auto end = std::ceil(max_offset / size);
	if (!(start >= -LIMIT) || !(end <= LIMIT)) {
		throw InvalidInputException("ST_AsGrid: the column or row of a cell is out of range, use larger cells or an "
		                            "origin closer to the geometry.");
	}
	return {static_cast<int64_t>(start), static_cast<int64_t>(end)};
}

void FillGridOfCells(const Context &context, const BoostSingle &geom, const idx_t sub_geom, const double x_origin,
                     const double y_origin, const double x_size, const double y_size, const bool all_touch,
                     vector<Value> &cells) {
	BoostBox extent;
	if (!TryGetExtent(geom, extent)) {
		return;
	}
	const auto x_min = bg::get<bg::min_corner, 0>(extent);
	const auto y_min = bg::get<bg::min_corner, 1>(extent);
	const auto x_max = bg::get<bg::max_corner, 0>(extent);
	const auto y_max = bg::get<bg::max_corner, 1>(extent);

	const auto x_direction = x_origin <= x_min ? 1.0 : -1.0;
	const auto y_direction = y_origin <= y_min ? 1.0 : -1.0;

	const auto x_min_offset = x_direction > 0 ? x_min - x_origin : x_origin - x_max;
	const auto x_max_offset = x_direction > 0 ? x_max - x_origin : x_origin - x_min;
	const auto y_min_offset = y_direction > 0 ? y_min - y_origin : y_origin - y_max;
	const auto y_max_offset = y_direction > 0 ? y_max - y_origin : y_origin - y_min;

	const auto [x_start, x_end] = GetCellRange(x_min_offset, x_max_offset, x_size);
	const auto [y_start, y_end] = GetCellRange(y_min_offset, y_max_offset, y_size);

	for (auto xi = x_start; xi < x_end; xi++) {
		for (auto yi = y_start; yi < y_end; yi++) {
			context.FastInterruptCheck();
			const auto x_0 = x_origin + x_direction * static_cast<double>(xi) * x_size;
			const auto y_0 = y_origin + y_direction * static_cast<double>(yi) * y_size;
			const auto x_1 = x_0 + x_direction * x_size;
			const auto y_1 = y_0 + y_direction * y_size;

			const auto c_xmin = std::min(x_0, x_1);
			const auto c_ymin = std::min(y_0, y_1);
			const auto c_xmax = std::max(x_0, x_1);
			const auto c_ymax = std::max(y_0, y_1);
			const auto c_x = 0.5 * (c_xmin + c_xmax);
			const auto c_y = 0.5 * (c_ymin + c_ymax);

			bool selected;
			if (all_touch) {
				BoostPolygon cell;
				cell.outer().push_back(BoostPoint {c_xmin, c_ymin});
				cell.outer().push_back(BoostPoint {c_xmin, c_ymax});
				cell.outer().push_back(BoostPoint {c_xmax, c_ymax});
				cell.outer().push_back(BoostPoint {c_xmax, c_ymin});
				cell.outer().push_back(BoostPoint {c_xmin, c_ymin});
				selected = EvalPredicate(BoostPredicate::INTERSECTS, geom, BoostSingle {std::move(cell)});
			} else {
				selected = EvalPredicate(BoostPredicate::CONTAINS_PROPERLY, geom, BoostSingle {BoostPoint {c_x, c_y}});
			}

			if (selected) {
				cells.push_back(Value::STRUCT({{"sub_geom", Value::INTEGER(static_cast<int32_t>(sub_geom))},
				                               {"col", Value::INTEGER(static_cast<int32_t>(xi))},
				                               {"row", Value::INTEGER(static_cast<int32_t>(yi))},
				                               {"x", Value::DOUBLE(c_x)},
				                               {"y", Value::DOUBLE(c_y)}}));
			}
		}
	}
}

template <bool HAS_ORIGIN>
void ExecuteAsGrid(DataChunk &args, ExpressionState &state, Vector &result) {
	constexpr idx_t SIZE_ARG = HAS_ORIGIN ? 3 : 1;
	constexpr idx_t ALL_TOUCH_ARG = HAS_ORIGIN ? 5 : 3;
	D_ASSERT(args.ColumnCount() == ALL_TOUCH_ARG + 1);

	vector<Value> inputs;
	for (idx_t row = 0; row < args.size(); row++) {
		inputs.clear();
		auto has_null = false;
		for (idx_t col = 0; col < args.ColumnCount(); col++) {
			inputs.push_back(args.data[col].GetValue(row));
			has_null = has_null || inputs.back().IsNull();
		}
		if (has_null) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}

		const auto &blob = StringValue::Get(inputs[0]);
		const auto geom = BoostSerde::Deserialize(blob.data(), blob.size());
		const auto all_touch = inputs[ALL_TOUCH_ARG].GetValue<bool>();

		const auto geom_type = Geometry::GetType(string_t(blob)).first;
		if (geom_type == GeometryType::POINT) {
			throw InvalidInputException("ST_AsGrid does not support POINT geometries.");
		}
		if (geom_type == GeometryType::LINESTRING && !all_touch) {
			throw InvalidInputException("ST_AsGrid does not support LINESTRING geometries when `all_touch` is false.");
		}

		const auto x_size = inputs[SIZE_ARG].GetValue<double>();
		const auto y_size = inputs[SIZE_ARG + 1].GetValue<double>();
		if (!(x_size > 0) || !(y_size > 0)) {
			throw InvalidInputException("ST_AsGrid: cell sizes must be positive.");
		}

		double x_origin;
		double y_origin;
		if constexpr (HAS_ORIGIN) {
			x_origin = inputs[1].GetValue<double>();
			y_origin = inputs[2].GetValue<double>();
		} else {
			BoostBox extent;
			bg::assign_inverse(extent);
			for (const auto &part : geom.Parts()) {
				BoostBox part_extent;
				if (TryGetExtent(part, part_extent)) {
					bg::expand(extent, part_extent);
				}
			}
			x_origin = bg::get<bg::min_corner, 0>(extent);
			y_origin = bg::get<bg::min_corner, 1>(extent);
		}

		vector<Value> cells;
		idx_t sub_geom = 0;
		ForEachSubGeometry(geom, [&](const BoostSingle &part) {
			FillGridOfCells(state.GetContext(), part, sub_geom++, x_origin, y_origin, x_size, y_size, all_touch, cells);
		});
		result.SetValue(row, Value::LIST(GeometryCellType(), std::move(cells)));
	}
}

void RegisterAsGrid(ExtensionLoader &loader) {
	FunctionBuilder::RegisterScalar(loader, "ST_AsGrid", [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.AddParameter("x_size", LogicalType::DOUBLE);
			variant.AddParameter("y_size", LogicalType::DOUBLE);
			variant.AddParameter("all_touch", LogicalType::BOOLEAN);
			variant.SetReturnType(LogicalType::LIST(GeometryCellType()));
			variant.SetFunction(ExecuteAsGrid<false>);
			variant.CanThrowErrors();
		});
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.AddParameter("x_origin", LogicalType::DOUBLE);
			variant.AddParameter("y_origin", LogicalType::DOUBLE);
			variant.AddParameter("x_size", LogicalType::DOUBLE);
			variant.AddParameter("y_size", LogicalType::DOUBLE);
			variant.AddParameter("all_touch", LogicalType::BOOLEAN);
			variant.SetReturnType(LogicalType::LIST(GeometryCellType()));
			variant.SetFunction(ExecuteAsGrid<true>);
			variant.CanThrowErrors();
		});
		func.SetDescription(R"(
			Returns the points at the centers of the uniform grid cells that cover the input geometry.

			Function returns an array of `GEOMETRY_CELL` struct objects, each one contain the following fields:

			| Field      | Type    | Description                                |
			|------------|---------|--------------------------------------------|
			| sub_geom   | INTEGER | Index of the sub-geometry within the input geometry |
			| col        | INTEGER | Column index of the grid cell              |
			| row        | INTEGER | Row index of the grid cell                 |
			| x          | DOUBLE  | X coordinate of the center of the grid cell |
			| y          | DOUBLE  | Y coordinate of the center of the grid cell |

			The `x_origin` and `y_origin` parameters specify the origin of the grid. In other words, they define the coordinates of the grid's bottom-left corner.
			The `x_size` and `y_size` parameters specify the width and height of each grid cell.

			In case the origin is not specified, the grid is assumed to start at the bottom-left corner
			of the bounding box of the input geometry.

			If `all_touch` is `true`, the result includes every cell that intersects the input geometry,
			otherwise, the result includes only cells whose center point is strictly contained in the input geometry.
		)");
		func.SetExample(R"(
			SELECT ST_AsGrid(ST_GeomFromText('POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))'), 0, 0, 0.1, 0.1, false);
		)");
		func.SetTag("ext", "spatial");
		func.SetTag("category", "construction");
	});
}

} // namespace

void RegisterBoostModule(ExtensionLoader &loader) {
	loader.RegisterType("GEOMETRY_CELL", GeometryCellType());

	RegisterAsGrid(loader);

	using PR = BoostPredicate;
	using BB = GeometryPredicateBBox;

	RegisterPredicate<PR::INTERSECTS, BB::INTERSECTS>(loader, "ST_Intersects",
	                                                  "Returns true if the geometries share any portion of space");
	RegisterPredicate<PR::DISJOINT, BB::INTERSECTS>(loader, "ST_Disjoint",
	                                                "Returns true if the geometries share no portion of space");
	RegisterPredicate<PR::CONTAINS, BB::ARG0_COVERS_ARG1>(
	    loader, "ST_Contains", "Returns true if the first geometry contains the second geometry");
	RegisterPredicate<PR::WITHIN, BB::ARG1_COVERS_ARG0>(
	    loader, "ST_Within", "Returns true if the first geometry is within the second geometry");
	RegisterPredicate<PR::COVERS, BB::ARG0_COVERS_ARG1>(
	    loader, "ST_Covers", "Returns true if every point of the second geometry lies in the first geometry");
	RegisterPredicate<PR::COVERED_BY, BB::ARG1_COVERS_ARG0>(
	    loader, "ST_CoveredBy", "Returns true if every point of the first geometry lies in the second geometry");
	RegisterPredicate<PR::TOUCHES, BB::INTERSECTS>(loader, "ST_Touches",
	                                               "Returns true if the geometries meet only along their boundaries");
	RegisterPredicate<PR::CROSSES, BB::INTERSECTS>(loader, "ST_Crosses",
	                                               "Returns true if the geometries cross each other");
	RegisterPredicate<PR::OVERLAPS, BB::INTERSECTS>(
	    loader, "ST_Overlaps",
	    "Returns true if the geometries share interior space without either containing the other");
	RegisterPredicate<PR::EQUALS, BB::EQUALS>(loader, "ST_Equals",
	                                          "Returns true if the geometries cover the same space");
	RegisterPredicate<PR::CONTAINS_PROPERLY, BB::ARG0_COVERS_ARG1>(
	    loader, "ST_ContainsProperly",
	    "Returns true if the second geometry lies in the interior of the first geometry, touching no part of its "
	    "boundary");
	RegisterPredicate<PR::WITHIN_PROPERLY, BB::ARG1_COVERS_ARG0>(
	    loader, "ST_WithinProperly",
	    "Returns true if the first geometry lies in the interior of the second geometry, touching no part of its "
	    "boundary");

	RegisterBinaryGeometry(loader, "ST_Intersection", ExecuteOverlay<BoostOverlay::INTERSECTION>,
	                       "Returns the shared portion of the two geometries");
	RegisterBinaryGeometry(loader, "ST_Union", ExecuteOverlay<BoostOverlay::UNION>,
	                       "Returns the combined area of the two geometries");
	RegisterBinaryGeometry(loader, "ST_Difference", ExecuteOverlay<BoostOverlay::DIFFERENCE>,
	                       "Returns the part of the first geometry that the second does not cover");
	RegisterBinaryGeometry(loader, "ST_SymDifference", ExecuteOverlay<BoostOverlay::SYM_DIFFERENCE>,
	                       "Returns the parts of both geometries that the other does not cover");
	RegisterBinaryGeometry(loader, "ST_ClosestPoint", ExecuteBinaryGeometryEmptyAsNull<ClosestPoint>,
	                       "Returns the point on the first geometry closest to the second");
	RegisterBinaryGeometry(loader, "ST_ShortestLine", ExecuteBinaryGeometryEmptyAsNull<ShortestLine>,
	                       "Returns the shortest line between the two geometries");

	RegisterUnaryGeometry(loader, "ST_ConvexHull", ExecuteUnaryGeometry<ConvexHull>,
	                      "Returns the smallest convex polygon enclosing the geometry");
	RegisterUnaryGeometry(loader, "ST_Envelope", ExecuteUnaryGeometry<Envelope>,
	                      "Returns the bounding rectangle of the geometry");
	RegisterUnaryGeometry(loader, "ST_PointOnSurface", ExecuteUnaryGeometry<PointOnSurface>,
	                      "Returns a point guaranteed to lie on the geometry");
	RegisterUnaryGeometry(loader, "ST_Boundary", ExecuteUnaryGeometryCollectionAsNull<Boundary>,
	                      "Returns the boundary of the geometry");
	RegisterUnaryGeometry(loader, "ST_Normalize", ExecuteUnaryGeometry<Normalize>,
	                      "Returns the geometry with its rings in canonical orientation");
	RegisterUnaryGeometry(loader, "ST_RemoveRepeatedPoints", ExecuteUnaryGeometry<RemoveRepeatedPoints>,
	                      "Returns the geometry with consecutive duplicate vertices removed");

	RegisterUnaryBool(loader, "ST_IsValid", ExecuteUnaryBool<IsValid>, "Returns true if the geometry is well formed");
	RegisterUnaryBool(loader, "ST_IsSimple", ExecuteUnaryBool<IsSimple>,
	                  "Returns true if the geometry does not intersect itself");
	RegisterUnaryBool(loader, "ST_IsRing", ExecuteUnaryBool<IsRing>,
	                  "Returns true if the geometry is a closed and simple linestring");

	FunctionBuilder::RegisterScalar(loader, "ST_Buffer", [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.AddParameter("distance", LogicalType::DOUBLE);
			variant.SetReturnType(LogicalType::GEOMETRY());
			variant.SetResolveTypes(GeoTypes::PropagateCRS);
			variant.SetFunction(ExecuteBuffer);
			variant.CanThrowErrors();
		});
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.AddParameter("distance", LogicalType::DOUBLE);
			variant.AddParameter("num_triangles", LogicalType::INTEGER);
			variant.SetReturnType(LogicalType::GEOMETRY());
			variant.SetResolveTypes(GeoTypes::PropagateCRS);
			variant.SetFunction(ExecuteBufferSegments);
			variant.CanThrowErrors();
		});
		func.SetDescription("Returns a geometry covering everything within the given distance of the input");
		func.SetTag("ext", "spatial");
		func.SetTag("category", "construction");
	});

	FunctionBuilder::RegisterScalar(loader, "ST_Simplify", [&](ScalarFunctionBuilder &func) {
		func.AddVariant([&](ScalarFunctionVariantBuilder &variant) {
			variant.AddParameter("geom", LogicalType::GEOMETRY());
			variant.AddParameter("tolerance", LogicalType::DOUBLE);
			variant.SetReturnType(LogicalType::GEOMETRY());
			variant.SetResolveTypes(GeoTypes::PropagateCRS);
			variant.SetFunction(ExecuteSimplify);
			variant.CanThrowErrors();
		});
		func.SetDescription("Returns a simplified version of the geometry, keeping vertices beyond the tolerance");
		func.SetTag("ext", "spatial");
		func.SetTag("category", "construction");
	});

	RegisterGeometryAggregate<ST_Union_Agg_Impl>(loader, "ST_Union_Agg",
	                                             "Computes the union of a set of input geometries");
	RegisterGeometryAggregate<ST_Union_Agg_Impl>(
	    loader, "ST_MemUnion_Agg",
	    "Computes the union of a set of input geometries, merging them one at a time rather than all at once");
	RegisterGeometryAggregate<ST_Intersection_Agg_Impl>(loader, "ST_Intersection_Agg",
	                                                    "Computes the intersection of a set of input geometries");
}

} // namespace duckdb
