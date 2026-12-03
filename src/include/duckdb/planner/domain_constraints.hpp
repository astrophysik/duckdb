//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/domain_constraints.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types.hpp"

namespace duckdb {

class Binder;
class ClientContext;
class Expression;
class TableCatalogEntry;

class DomainConstraints {
public:
	static unique_ptr<Expression> AddCastToType(ClientContext &context, optional_ptr<Binder> binder,
	                                            unique_ptr<Expression> expr, const LogicalType &type,
	                                            bool try_cast = false);
	static unique_ptr<Expression> AddCheck(ClientContext &context, optional_ptr<Binder> binder,
	                                       unique_ptr<Expression> expr, const LogicalType &type, bool try_cast = false);
	static void AddChecks(ClientContext &context, optional_ptr<Binder> binder, const TableCatalogEntry &table,
	                      vector<unique_ptr<Expression>> &values);
};

} // namespace duckdb
