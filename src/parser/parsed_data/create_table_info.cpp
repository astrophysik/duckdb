#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

CreateTableInfo::CreateTableInfo() : CreateInfo(CatalogType::TABLE_ENTRY, Identifier::InvalidSchema()) {
}

CreateTableInfo::CreateTableInfo(QualifiedName qualified_name_p) : CreateInfo(CatalogType::TABLE_ENTRY) {
	SetQualifiedName(std::move(qualified_name_p));
}

CreateTableInfo::CreateTableInfo(SchemaCatalogEntry &schema, const Identifier &name_p)
    : CreateTableInfo(schema.GetQualifiedName(name_p)) {
}

unique_ptr<CreateInfo> CreateTableInfo::Copy() const {
	auto result = make_uniq<CreateTableInfo>(GetQualifiedName());
	CopyProperties(*result);
	result->columns = columns.Copy();
	for (auto &constraint : constraints) {
		result->constraints.push_back(constraint->Copy());
	}
	for (auto &partition : partition_keys) {
		result->partition_keys.push_back(partition->Copy());
	}
	for (auto &order : sort_keys) {
		result->sort_keys.push_back(order->Copy());
	}
	result->serial_columns = serial_columns;
	result->row_type_oid = row_type_oid;
	for (auto &option : options) {
		result->options.emplace(option.first, option.second->Copy());
	}
	if (query) {
		result->query = unique_ptr_cast<SQLStatement, SelectStatement>(query->Copy());
	}
	return std::move(result);
}

optional_idx CreateTableInfo::FindNotNullConstraint(LogicalIndex column) const {
	for (idx_t constraint_idx = 0; constraint_idx < constraints.size(); constraint_idx++) {
		auto &constraint = *constraints[constraint_idx];
		if (constraint.type == ConstraintType::NOT_NULL && constraint.Cast<NotNullConstraint>().index == column) {
			return constraint_idx;
		}
	}
	return optional_idx();
}

static void CollectColumnNames(const ParsedExpression &expr, case_insensitive_set_t &names) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		names.insert(expr.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName());
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectColumnNames(child, names); });
}

static string DefaultConstraintName(const CreateTableInfo &base, const Constraint &constraint) {
	auto &table = base.GetTableName();
	switch (constraint.type) {
	case ConstraintType::UNIQUE: {
		auto &unique = constraint.Cast<UniqueConstraint>();
		if (unique.IsPrimaryKey()) {
			return table + "_pkey";
		}
		if (unique.HasIndex()) {
			return table + "_" + base.columns.GetColumn(unique.GetIndex()).Name() + "_key";
		}
		return table + "_" + StringUtil::Join(unique.GetColumnNames(), "_") + "_key";
	}
	case ConstraintType::CHECK: {
		case_insensitive_set_t columns;
		CollectColumnNames(*constraint.Cast<CheckConstraint>().expression, columns);
		return columns.size() == 1 ? table + "_" + *columns.begin() + "_check" : table + "_check";
	}
	case ConstraintType::FOREIGN_KEY:
		return table + "_" + StringUtil::Join(constraint.Cast<ForeignKeyConstraint>().fk_columns, "_") + "_fkey";
	case ConstraintType::NOT_NULL:
		return table + "_" + base.columns.GetColumn(constraint.Cast<NotNullConstraint>().index).Name() + "_not_null";
	default:
		throw InternalException("Unrecognized constraint type in DefaultConstraintName");
	}
}

void CreateTableInfo::NameConstraints() {
	unordered_set<string> names;
	for (auto &constraint : constraints) {
		const auto &name = constraint->constraint_name;
		if (!name.empty() && !names.insert(name).second) {
			auto extra_info = Exception::InitializeExtraInfo("ENTRY_ALREADY_EXISTS", optional_idx());
			extra_info["type"] = "Constraint";
			throw CatalogException(extra_info,
			                       StringUtil::Format("constraint \"%s\" for relation \"%s\" already exists", name,
			                                          GetTableName().GetIdentifierName()));
		}
	}
	for (auto &constraint : constraints) {
		if (!constraint->constraint_name.empty()) {
			continue;
		}
		auto name = DefaultConstraintName(*this, *constraint);
		auto candidate = name;
		for (idx_t attempt = 1; names.contains(candidate); attempt++) {
			candidate = name + to_string(attempt);
		}
		names.insert(candidate);
		constraint->constraint_name = candidate;
	}
}

string CreateTableInfo::ExtraOptionsToString() const {
	string ret;
	if (!partition_keys.empty()) {
		ret += " PARTITIONED BY (";
		for (auto &partition : partition_keys) {
			ret += partition->ToString() + ",";
		}
		ret.pop_back();
		ret += ")";
	}
	if (!sort_keys.empty()) {
		ret += " SORTED BY (";
		for (auto &order : sort_keys) {
			ret += order->ToString() + ",";
		}
		ret.pop_back();
		ret += ")";
	}
	if (!options.empty()) {
		ret += " WITH (";
		for (auto &entry : options) {
			ret += "'" + entry.first + "'=" + entry.second->ToString() + ",";
		}
		ret.pop_back();
		ret += ")";
	}
	return ret;
}

string CreateTableInfo::ToString() const {
	string ret = GetCreatePrefix("TABLE");
	ret += QualifiedNameToString();

	if (query != nullptr) {
		ret += TableCatalogEntry::ColumnNamesToSQL(columns);
		ret += ExtraOptionsToString();
		ret += " AS " + query->ToString();
	} else {
		ret += TableCatalogEntry::ColumnsToSQL(columns, constraints);
		ret += ExtraOptionsToString();
		ret += ";";
	}
	return ret;
}

} // namespace duckdb
