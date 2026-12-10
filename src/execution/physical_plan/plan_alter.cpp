#include "duckdb/catalog/catalog.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/execution/operator/schema/physical_alter.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalAlter &op) {
	if (op.children.empty()) {
		return Make<PhysicalAlter>(std::move(op.info), op.estimated_cardinality);
	}
	D_ASSERT(op.children.size() == 1);
	auto &plan = CreatePlan(*op.children[0]);
	auto &catalog = Catalog::GetDDLCatalog(context, op.info->GetCatalogType(), op.info->GetQualifiedName().Catalog());
	return catalog.PlanAlter(context, *this, op, plan);
}

} // namespace duckdb
