#include "duckdb/planner/domain_constraints.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/array_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/constraints/bound_check_constraint.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

static constexpr const char *DOMAIN_CHECK_FUNCTION = "domain_check";
static constexpr idx_t MAX_DOMAIN_CHAIN = 1000;

namespace {

struct DomainCheckNode {
	string domain_name;
	LogicalType value_type;
	bool not_null = false;
	vector<unique_ptr<BoundCheckConstraint>> checks;
	//! The index of the first of checks among the expressions of the executor of domain_check
	idx_t first_check = 0;
	vector<unique_ptr<DomainCheckNode>> children;
};

} // namespace

static optional_ptr<TypeCatalogEntry> BaseDomain(ClientContext &context, TypeCatalogEntry &domain) {
	auto base_domain_oid = domain.domain_info->base_domain_oid;
	if (!base_domain_oid) {
		return nullptr;
	}
	auto &catalog = domain.ParentCatalog();
	auto entry = catalog.LookupOid(catalog.GetCatalogTransaction(context), base_domain_oid);
	D_ASSERT(entry && entry->type == CatalogType::TYPE_ENTRY && entry->Cast<TypeCatalogEntry>().IsDomain());
	return entry->Cast<TypeCatalogEntry>();
}

static unique_ptr<DomainCheckNode> BindNode(ClientContext &context, optional_ptr<Binder> binder,
                                            const LogicalType &type, idx_t &check_count) {
	auto node = make_uniq<DomainCheckNode>();
	node->value_type = type;
	if (auto domain = TypeCatalogEntry::TryGetDomain(context, type)) {
		vector<reference<TypeCatalogEntry>> chain;
		for (auto link = domain; link; link = BaseDomain(context, *link)) {
			if (chain.size() == MAX_DOMAIN_CHAIN) {
				throw InternalException("domain %s is defined over itself", domain->name.GetIdentifierName());
			}
			Binder::RegisterEntryRead(binder, context, *link);
			chain.push_back(*link);
		}
		node->domain_name = domain->name.GetIdentifierName();
		node->value_type = TypeCatalogEntry::WithoutDomain(type);
		for (auto &link : chain) {
			node->not_null = node->not_null || link.get().domain_info->IsNotNull();
		}
		for (auto link = chain.rbegin(); link != chain.rend(); ++link) {
			auto &entry = link->get();
			auto constraints = Binder::BindDomainConstraints(context, entry.ParentSchema(context), entry.name,
			                                                 *entry.domain_info, node->value_type);
			for (auto &constraint : constraints) {
				if (constraint->type == ConstraintType::CHECK) {
					node->checks.push_back(
					    unique_ptr_cast<BoundConstraint, BoundCheckConstraint>(std::move(constraint)));
				}
			}
		}
		node->first_check = check_count;
		check_count += node->checks.size();
	}
	auto &value_type = node->value_type;
	bool has_children = false;
	auto add_child = [&](const LogicalType &child_type) {
		auto child = BindNode(context, binder, child_type, check_count);
		has_children = has_children || child;
		node->children.push_back(std::move(child));
	};
	switch (value_type.id()) {
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP:
		add_child(ListType::GetChildType(value_type));
		break;
	case LogicalTypeId::ARRAY:
		add_child(ArrayType::GetChildType(value_type));
		break;
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
		for (auto &child : StructType::GetChildTypes(value_type)) {
			add_child(child.second);
		}
		break;
	default:
		break;
	}
	if (!has_children) {
		node->children.clear();
	}
	if (!node->not_null && node->checks.empty() && !has_children) {
		return nullptr;
	}
	return node;
}

//! Adds the checks of the tree in the order BindNode numbers them
static void AddCheckExpressions(ExpressionExecutor &executor, const DomainCheckNode &node) {
	D_ASSERT(node.checks.empty() || executor.expressions.size() == node.first_check);
	for (auto &check : node.checks) {
		executor.AddExpression(*check->expression);
	}
	for (auto &child : node.children) {
		if (child) {
			AddCheckExpressions(executor, *child);
		}
	}
}

namespace {

class DomainViolations {
public:
	explicit DomainViolations(optional_ptr<vector<uint8_t>> rows_p) : rows(rows_p) {
	}

	bool Marking() const {
		return rows != nullptr;
	}

	template <class MESSAGE>
	void Report(idx_t row, MESSAGE &&message) {
		if (!rows) {
			throw ConstraintException(message());
		}
		Mark(row);
	}

	void Mark(idx_t row) {
		(*rows)[row] = 1;
		found = true;
	}

	bool Found() const {
		return found;
	}

private:
	optional_ptr<vector<uint8_t>> rows;
	bool found = false;
};

} // namespace

static void CheckNode(const DomainCheckNode &node, ExpressionExecutor &executor, const Vector &values, idx_t count,
                      DomainViolations &violations);

static void CheckValues(const DomainCheckNode &node, ExpressionExecutor &executor, const Vector &values, idx_t count,
                        DomainViolations &violations) {
	if (node.not_null) {
		auto validity = values.Validity();
		if (validity.CanHaveNull()) {
			for (idx_t row = 0; row < count; row++) {
				if (!validity.IsValid(row)) {
					violations.Report(row, [&] {
						return StringUtil::Format("domain %s does not allow null values", node.domain_name);
					});
				}
			}
		}
	}
	if (node.checks.empty()) {
		return;
	}
	for (idx_t offset = 0; offset < count; offset += STANDARD_VECTOR_SIZE) {
		auto size = MinValue<idx_t>(STANDARD_VECTOR_SIZE, count - offset);
		DataChunk chunk;
		chunk.InitializeEmpty(vector<LogicalType> {node.value_type});
		if (size == count) {
			chunk.data[0].Reinterpret(values);
		} else {
			SelectionVector window_sel(size);
			for (idx_t i = 0; i < size; i++) {
				window_sel.set_index(i, offset + i);
			}
			chunk.data[0].Reinterpret(Vector(values, window_sel, size));
		}
		chunk.CheckCardinality(size);
		executor.SetChunk(chunk);
		for (idx_t check_idx = 0; check_idx < node.checks.size(); check_idx++) {
			Vector result(LogicalType::INTEGER, size);
			executor.ExecuteExpression(node.first_check + check_idx, result);
			idx_t row = offset;
			for (auto entry : result.Values<int32_t>()) {
				if (entry.IsValid() && entry.GetValue() == 0) {
					violations.Report(row, [&] {
						return StringUtil::Format("value for domain %s violates check constraint \"%s\"",
						                          node.domain_name, node.checks[check_idx]->source.constraint_name);
					});
				}
				row++;
			}
		}
	}
}

static void CheckElements(const DomainCheckNode &child, ExpressionExecutor &executor, const Vector &elements,
                          const SelectionVector &sel, const vector<idx_t> &owners, DomainViolations &violations) {
	if (owners.empty()) {
		return;
	}
	Vector slice(elements, sel, owners.size());
	if (!violations.Marking()) {
		CheckNode(child, executor, slice, owners.size(), violations);
		return;
	}
	vector<uint8_t> marks(owners.size(), 0);
	DomainViolations element_violations(&marks);
	CheckNode(child, executor, slice, owners.size(), element_violations);
	if (!element_violations.Found()) {
		return;
	}
	for (idx_t i = 0; i < owners.size(); i++) {
		if (marks[i]) {
			violations.Mark(owners[i]);
		}
	}
}

static void CheckNested(const DomainCheckNode &node, ExpressionExecutor &executor, const Vector &values, idx_t count,
                        DomainViolations &violations) {
	UnifiedVectorFormat format;
	values.ToUnifiedFormat(format);
	switch (node.value_type.id()) {
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP: {
		auto entries = UnifiedVectorFormat::GetData<list_entry_t>(format);
		idx_t total = 0;
		for (idx_t row = 0; row < count; row++) {
			auto idx = format.sel->get_index(row);
			if (format.validity.RowIsValid(idx)) {
				total += entries[idx].length;
			}
		}
		SelectionVector sel(total);
		vector<idx_t> owners;
		owners.reserve(total);
		for (idx_t row = 0; row < count; row++) {
			auto idx = format.sel->get_index(row);
			if (!format.validity.RowIsValid(idx)) {
				continue;
			}
			auto &entry = entries[idx];
			for (idx_t i = 0; i < entry.length; i++) {
				sel.set_index(owners.size(), entry.offset + i);
				owners.push_back(row);
			}
		}
		CheckElements(*node.children[0], executor, ListVector::GetChild(values), sel, owners, violations);
		break;
	}
	case LogicalTypeId::ARRAY: {
		auto array_size = ArrayType::GetSize(node.value_type);
		idx_t valid = 0;
		for (idx_t row = 0; row < count; row++) {
			valid += format.validity.RowIsValid(format.sel->get_index(row)) ? 1 : 0;
		}
		SelectionVector sel(valid * array_size);
		vector<idx_t> owners;
		owners.reserve(valid * array_size);
		for (idx_t row = 0; row < count; row++) {
			auto idx = format.sel->get_index(row);
			if (!format.validity.RowIsValid(idx)) {
				continue;
			}
			for (idx_t i = 0; i < array_size; i++) {
				sel.set_index(owners.size(), idx * array_size + i);
				owners.push_back(row);
			}
		}
		CheckElements(*node.children[0], executor, ArrayVector::GetChild(values), sel, owners, violations);
		break;
	}
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE: {
		SelectionVector sel(count);
		vector<idx_t> owners;
		owners.reserve(count);
		for (idx_t row = 0; row < count; row++) {
			auto idx = format.sel->get_index(row);
			if (format.validity.RowIsValid(idx)) {
				sel.set_index(owners.size(), idx);
				owners.push_back(row);
			}
		}
		auto &fields = StructVector::GetEntries(values);
		for (idx_t i = 0; i < node.children.size(); i++) {
			if (node.children[i]) {
				CheckElements(*node.children[i], executor, fields[i], sel, owners, violations);
			}
		}
		break;
	}
	default:
		break;
	}
}

static void CheckNode(const DomainCheckNode &node, ExpressionExecutor &executor, const Vector &values, idx_t count,
                      DomainViolations &violations) {
	if (count == 0) {
		return;
	}
	CheckValues(node, executor, values, count, violations);
	if (!node.children.empty()) {
		CheckNested(node, executor, values, count, violations);
	}
}

namespace {

struct DomainCheckBindData : public FunctionData {
	DomainCheckBindData(shared_ptr<const DomainCheckNode> root_p, bool try_cast_p)
	    : root(std::move(root_p)), try_cast(try_cast_p) {
	}

	shared_ptr<const DomainCheckNode> root;
	bool try_cast;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DomainCheckBindData>(root, try_cast);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<DomainCheckBindData>();
		return root == other.root && try_cast == other.try_cast;
	}
};

struct DomainCheckLocalState : public FunctionLocalState {
	explicit DomainCheckLocalState(ClientContext &context) : executor(context) {
	}

	ExpressionExecutor executor;
};

} // namespace

static void DomainCheckFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &expr = state.expr.Cast<BoundFunctionExpression>();
	auto &data = expr.BindInfo()->Cast<DomainCheckBindData>();
	auto &local = ExecuteFunctionState::GetFunctionState(state)->Cast<DomainCheckLocalState>();
	auto &input = args.data[0];
	auto count = args.size();
	if (!data.try_cast) {
		DomainViolations violations(nullptr);
		CheckNode(*data.root, local.executor, input, count, violations);
		result.Reinterpret(input);
		return;
	}
	vector<uint8_t> rows(count, 0);
	DomainViolations violations(&rows);
	CheckNode(*data.root, local.executor, input, count, violations);
	if (!violations.Found()) {
		result.Reinterpret(input);
		return;
	}
	VectorOperations::Copy(input, result, count, 0, 0);
	for (idx_t row = 0; row < count; row++) {
		if (rows[row]) {
			FlatVector::SetNull(result, row, true);
		}
	}
}

static unique_ptr<FunctionLocalState> InitDomainCheckState(ExpressionState &state, const BoundFunctionExpression &expr,
                                                           FunctionData *bind_data) {
	auto &data = bind_data->Cast<DomainCheckBindData>();
	auto result = make_uniq<DomainCheckLocalState>(state.GetContext());
	AddCheckExpressions(result->executor, *data.root);
	return std::move(result);
}

static bool IsCheckOf(const Expression &expr, const LogicalType &type, bool try_cast) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &function = expr.Cast<BoundFunctionExpression>();
	if (function.Function().GetInitStateCallback() != InitDomainCheckState || expr.GetReturnType() != type ||
	    ExtensionTypeInfo::GetCatalogOid(expr.GetReturnType()) != ExtensionTypeInfo::GetCatalogOid(type)) {
		return false;
	}
	// a check in try mode turns violations into NULL, which a strict check must still reject
	return try_cast || !function.BindInfo()->Cast<DomainCheckBindData>().try_cast;
}

unique_ptr<Expression> DomainConstraints::AddCheck(ClientContext &context, optional_ptr<Binder> binder,
                                                   unique_ptr<Expression> expr, const LogicalType &type,
                                                   bool try_cast) {
	if (!TypeCatalogEntry::ContainsDomain(type) || IsCheckOf(*expr, type, try_cast)) {
		return expr;
	}
	idx_t check_count = 0;
	shared_ptr<const DomainCheckNode> root = BindNode(context, binder, type, check_count);
	if (!root) {
		return expr;
	}
	auto location = expr->GetQueryLocation();
	ScalarFunction function(DOMAIN_CHECK_FUNCTION, {expr->GetReturnType()}, type, DomainCheckFunction, nullptr, nullptr,
	                        InitDomainCheckState);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetErrorMode(FunctionErrors::CAN_THROW_RUNTIME_ERROR);
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(expr));
	auto result = make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(children),
	                                                 make_uniq<DomainCheckBindData>(std::move(root), try_cast));
	result->SetQueryLocation(location);
	return std::move(result);
}

void DomainConstraints::AddChecks(ClientContext &context, optional_ptr<Binder> binder, const TableCatalogEntry &table,
                                  vector<unique_ptr<Expression>> &values) {
	idx_t index = 0;
	for (auto &column : table.GetColumns().Physical()) {
		values[index] = AddCheck(context, binder, std::move(values[index]), column.Type());
		index++;
	}
}

unique_ptr<Expression> DomainConstraints::AddCastToType(ClientContext &context, optional_ptr<Binder> binder,
                                                        unique_ptr<Expression> expr, const LogicalType &type,
                                                        bool try_cast) {
	if (!TypeCatalogEntry::ContainsDomain(type) && !TypeCatalogEntry::ContainsDomain(expr->GetReturnType())) {
		return BoundCastExpression::AddCastToType(context, std::move(expr), type, try_cast);
	}
	if (IsCheckOf(*expr, type, try_cast)) {
		return expr;
	}
	auto original = expr.get();
	expr = BoundCastExpression::AddCastToType(context, std::move(expr), type, try_cast);
	expr = AddCheck(context, binder, std::move(expr), type, try_cast);
	if (expr.get() == original) {
		expr =
		    BoundCastExpression::Create(std::move(expr), type, BoundCastInfo(DefaultCasts::ReinterpretCast), try_cast);
	}
	return expr;
}

} // namespace duckdb
