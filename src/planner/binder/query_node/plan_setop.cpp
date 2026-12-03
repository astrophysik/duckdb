#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/domain_constraints.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/query_node/bound_set_operation_node.hpp"
#include "duckdb/function/table/read_csv.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

//! Whether a value of the source type has to be checked against a domain of the target type to take it
static bool TakesDomain(const LogicalType &source, const LogicalType &target) {
	if (!TypeCatalogEntry::ContainsDomain(target)) {
		return false;
	}
	return source != target || !TypeCatalogEntry::ContainsDomain(source) ||
	       ExtensionTypeInfo::GetCatalogOid(source) != ExtensionTypeInfo::GetCatalogOid(target);
}

// Optionally push a PROJECTION operator
unique_ptr<LogicalOperator> Binder::CastLogicalOperatorToTypes(const vector<LogicalType> &source_types,
                                                               const vector<LogicalType> &target_types,
                                                               unique_ptr<LogicalOperator> op) {
	D_ASSERT(op);
	D_ASSERT(source_types.size() == target_types.size());
	bool takes_domain = false;
	for (idx_t i = 0; i < target_types.size(); i++) {
		takes_domain = takes_domain || TakesDomain(source_types[i], target_types[i]);
	}
	auto needs_cast = [&](idx_t i) {
		return source_types[i] != target_types[i] || TakesDomain(source_types[i], target_types[i]);
	};
	auto add_cast = [&](unique_ptr<Expression> expr, idx_t i) {
		if (TakesDomain(source_types[i], target_types[i])) {
			return DomainConstraints::AddCastToType(context, this, std::move(expr), target_types[i]);
		}
		return BoundCastExpression::AddCastToType(context, std::move(expr), target_types[i]);
	};
	auto node = op.get();
	if (source_types == target_types && !takes_domain) {
		bool has_cast = false;
		if (node->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			for (auto &expression : node->expressions) {
				if (BoundCastExpression::IsCast(*expression)) {
					has_cast = true;
					break;
				}
			}
		}
		if (!has_cast) {
			return op;
		}
	}
	if (node->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		D_ASSERT(node->expressions.size() == source_types.size());
		// add the casts to the selection list
		for (idx_t i = 0; i < target_types.size(); i++) {
			if (needs_cast(i)) {
				// differing types, have to add a cast
				auto cur_alias = node->expressions[i]->GetAlias();
				node->expressions[i] = add_cast(std::move(node->expressions[i]), i);
				node->expressions[i]->SetAlias(cur_alias);
			}
		}
		return op;
	} else {
		if (source_types == target_types && !takes_domain) {
			return op;
		}
		// found a non-projection operator
		// push a new projection containing the casts

		// fetch the set of column bindings
		auto setop_columns = op->GetColumnBindings();
		D_ASSERT(setop_columns.size() == source_types.size());

		// now generate the expression list
		vector<unique_ptr<Expression>> select_list;
		for (idx_t i = 0; i < target_types.size(); i++) {
			unique_ptr<Expression> result = make_uniq<BoundColumnRefExpression>(source_types[i], setop_columns[i]);
			if (needs_cast(i)) {
				// add a cast only if the source and target types are not equivalent
				result = add_cast(std::move(result), i);
			}
			select_list.push_back(std::move(result));
		}
		auto projection = make_uniq<LogicalProjection>(GenerateTableIndex(), std::move(select_list));
		projection->children.push_back(std::move(op));
		return std::move(projection);
	}
}

unique_ptr<LogicalOperator> Binder::CreatePlan(BoundSetOperationNode &node) {
	// create actual logical ops for setops
	LogicalOperatorType logical_type = LogicalOperatorType::LOGICAL_INVALID;
	switch (node.setop_type) {
	case SetOperationType::UNION:
	case SetOperationType::UNION_BY_NAME:
		logical_type = LogicalOperatorType::LOGICAL_UNION;
		break;
	case SetOperationType::EXCEPT:
		logical_type = LogicalOperatorType::LOGICAL_EXCEPT;
		break;
	case SetOperationType::INTERSECT:
		logical_type = LogicalOperatorType::LOGICAL_INTERSECT;
		break;
	default:
		throw InternalException("Unsupported logical operator type for set-operation");
	}
	// Generate the logical plan for the children of the set operation

	D_ASSERT(node.bound_children.size() >= 2);
	vector<unique_ptr<LogicalOperator>> children;
	for (auto &child : node.bound_children) {
		// construct the logical plan for the child node
		auto child_node = std::move(child.plan);
		// push casts for the target types
		child_node = CastLogicalOperatorToTypes(child.types, node.types, std::move(child_node));
		children.push_back(std::move(child_node));
	}
	auto root = make_uniq<LogicalSetOperation>(node.setop_index, node.types.size(), std::move(children), logical_type,
	                                           node.setop_all);
	return VisitQueryNode(node, std::move(root));
}

} // namespace duckdb
