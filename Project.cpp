// Sina Database - educational in-memory DBMS with file persistence.
// Features: INT/STRING/FLOAT types, NULL / NOT NULL, composite primary keys,
// composite + self-referencing foreign keys, automatic indexes, atomic saves
// with rollback, and a small SQL subset.
// Build:  g++ -std=c++17 -O2 -Wall -Wextra sina_db.cpp -o sina_db
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// ---------------------------------------------------------------- helpers ---
enum class DataType { INT = 0, STRING = 1, FLOAT = 2 };  // numeric values are persisted

// A cell value: std::nullopt is SQL NULL (never equal to anything, not indexed).
using Value = std::optional<std::string>;

const char* typeName(DataType t) {
    switch (t) {
        case DataType::INT: return "INT";
        case DataType::FLOAT: return "FLOAT";
        default: return "STRING";
    }
}

inline bool isSpaceChar(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

bool iequals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

std::string trim(const std::string& s) {
    std::size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> splitCsv(const std::string& s) {
    std::vector<std::string> out;
    std::string item;
    for (char ch : s + ",") {
        if (ch == ',') { item = trim(item); if (!item.empty()) out.push_back(item); item.clear(); }
        else item += ch;
    }
    return out;
}

std::string joinNames(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) out += (i ? ", " : "") + v[i];
    return out;
}

bool isIdentifier(const std::string& s) {
    if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    });
}

// Validates a value for a type and produces its canonical text form
// ("+007" -> "7", "1.50" -> "1.5"), so equality, indexes, PK and FK
// comparisons work on the real value instead of on the raw spelling.
bool tryCanonicalize(DataType type, const std::string& value, std::string& out) {
    switch (type) {
        case DataType::STRING:
            out = value;
            return true;
        case DataType::INT: {
            if (value.empty() || isSpaceChar(value.front())) return false;
            errno = 0;
            char* end = nullptr;
            long long v = std::strtoll(value.c_str(), &end, 10);
            if (errno == ERANGE || end != value.c_str() + value.size()) return false;
            out = std::to_string(v);
            return true;
        }
        case DataType::FLOAT: {
            if (value.empty()) return false;
            for (char ch : value)  // reject "nan", "inf", hex floats
                if (std::string_view("0123456789+-.eE").find(ch) == std::string_view::npos) return false;
            errno = 0;
            char* end = nullptr;
            double d = std::strtod(value.c_str(), &end);
            if (errno == ERANGE || end != value.c_str() + value.size() || !std::isfinite(d)) return false;
            char buf[64];
            auto r = std::to_chars(buf, buf + sizeof buf, d);  // shortest round-trip form
            if (r.ec != std::errc()) return false;
            out.assign(buf, r.ptr);
            return true;
        }
    }
    return false;
}

// Length-prefixed so ("ab","c") and ("a","bc") can never collide.
std::string encodeKey(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) out += std::to_string(p.size()) + ":" + p;
    return out;
}

// Thrown when stdin is closed (Ctrl+D / end of piped input) so we can exit cleanly.
struct InputClosed {};

// ------------------------------------------------------------ data model ---
struct Column {
    std::string name;
    DataType type;
    bool primaryKey = false;  // several columns flagged => composite primary key
    bool notNull = false;     // primary-key columns are implicitly NOT NULL
    Column(const std::string& n, DataType t, bool pk = false, bool nn = false)
        : name(n), type(t), primaryKey(pk), notNull(nn) {}
};

// FOREIGN KEY (columns...) REFERENCES refTable (refColumns...)
// refColumns must be exactly the primary-key columns of refTable (any order).
struct ForeignKey {
    std::vector<std::string> columns;
    std::string refTable;
    std::vector<std::string> refColumns;
};

class Record {
    int id_;
    std::vector<Value> values_;
public:
    Record(int id, std::vector<Value> values) : id_(id), values_(std::move(values)) {}
    int getId() const { return id_; }
    const std::vector<Value>& getValues() const { return values_; }
    void setValue(std::size_t i, const Value& v) {
        if (i >= values_.size()) throw std::out_of_range("Column index out of range");
        values_[i] = v;
    }
    const Value& getValue(std::size_t i) const {
        if (i >= values_.size()) throw std::out_of_range("Column index out of range");
        return values_[i];
    }
};

class TableSchema {
    std::string tableName_;
    std::vector<Column> columns_;
    std::vector<ForeignKey> fks_;
public:
    TableSchema() = default;
    TableSchema(const std::string& n, const std::vector<Column>& c, const std::vector<ForeignKey>& f = {})
        : tableName_(n), columns_(c), fks_(f) {}
    const std::string& getTableName() const { return tableName_; }
    const std::vector<Column>& getColumns() const { return columns_; }
    const std::vector<ForeignKey>& getForeignKeys() const { return fks_; }
    int getColumnIndex(const std::string& name) const {
        for (std::size_t i = 0; i < columns_.size(); ++i)
            if (columns_[i].name == name) return static_cast<int>(i);
        return -1;
    }
    std::vector<std::size_t> pkIndexes() const {
        std::vector<std::size_t> out;
        for (std::size_t i = 0; i < columns_.size(); ++i) if (columns_[i].primaryKey) out.push_back(i);
        return out;
    }
    std::vector<std::string> pkNames() const {
        std::vector<std::string> out;
        for (std::size_t i : pkIndexes()) out.push_back(columns_[i].name);
        return out;
    }
    bool isNullable(std::size_t i) const { return !columns_[i].primaryKey && !columns_[i].notNull; }

    // Returns the canonical value (or NULL) or throws a descriptive error.
    Value canonicalValue(std::size_t i, const Value& v) const {
        if (i >= columns_.size()) throw std::out_of_range("Column index out of range");
        if (!v) {
            if (!isNullable(i)) throw std::runtime_error("Column '" + columns_[i].name + "' cannot be NULL");
            return std::nullopt;
        }
        std::string out;
        if (!tryCanonicalize(columns_[i].type, *v, out))
            throw std::runtime_error("Invalid value '" + *v + "' for column '" + columns_[i].name +
                                     "' (expected " + typeName(columns_[i].type) + ")");
        return out;
    }
    std::vector<Value> canonicalRecord(const std::vector<Value>& v) const {
        if (v.size() != columns_.size())
            throw std::runtime_error("Expected " + std::to_string(columns_.size()) + " value(s) but got " +
                                     std::to_string(v.size()));
        std::vector<Value> out;
        out.reserve(v.size());
        for (std::size_t i = 0; i < v.size(); ++i) out.push_back(canonicalValue(i, v[i]));
        return out;
    }
};

// WHERE column = value | column IS NULL | column IS NOT NULL.  No condition = all rows.
struct Condition {
    enum Op { Eq, IsNull, IsNotNull } op = Eq;
    std::string column;
    Value value;
};
Condition eqCondition(const std::string& column, const Value& v) {  // NULL maps to IS NULL
    Condition c;
    c.column = column;
    c.op = v ? Condition::Eq : Condition::IsNull;
    c.value = v;
    return c;
}

// Width in terminal cells (counts UTF-8 code points, so Persian/Unicode text aligns).
std::size_t displayWidth(const std::string& s) {
    std::size_t n = 0;
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) ++n;
    return n;
}
std::string show(const Value& v) { return v ? *v : "NULL"; }

void printRecords(const TableSchema& s, const std::vector<const Record*>& rows) {
    std::vector<std::string> headers{"ID"};
    for (const auto& c : s.getColumns()) headers.push_back(c.name);
    std::vector<std::size_t> w;
    for (const auto& h : headers) w.push_back(displayWidth(h));
    for (const Record* r : rows) {
        w[0] = std::max(w[0], std::to_string(r->getId()).size());
        for (std::size_t i = 0; i < r->getValues().size(); ++i) w[i + 1] = std::max(w[i + 1], displayWidth(show(r->getValue(i))));
    }
    auto line = [&](const std::vector<std::string>& cells) {
        for (std::size_t k = 0; k < cells.size(); ++k) {
            if (k) std::cout << " | ";
            std::cout << cells[k] << std::string(w[k] - displayWidth(cells[k]), ' ');
        }
        std::cout << "\n";
    };
    line(headers);
    for (std::size_t k = 0; k < w.size(); ++k) std::cout << (k ? "-+-" : "") << std::string(w[k], '-');
    std::cout << "\n";
    for (const Record* r : rows) {
        std::vector<std::string> cells{std::to_string(r->getId())};
        for (const auto& v : r->getValues()) cells.push_back(show(v));
        line(cells);
    }
    std::cout << rows.size() << " row(s)\n";
}

// -------------------------------------------------------------- database ---
class Database {
    using ValueIndex = std::map<std::string, std::set<int>>;
    std::string name_;
    std::string fileName_;
    std::map<std::string, TableSchema> tables_;
    std::map<std::string, std::vector<std::unique_ptr<Record>>> data_;
    std::map<std::string, int> nextIds_;
    // Indexes (all kept in sync on every write; NULLs are never indexed):
    //  indexes_[table][column][value]  -> record IDs
    //  pkIndex_[table][pkTuple]        -> record IDs (more than one means a violation)
    //  fkIndex_[table][fk#][tuple]     -> child record IDs, tuple in the PARENT's PK order
    std::map<std::string, std::map<std::string, ValueIndex>> indexes_;
    std::map<std::string, ValueIndex> pkIndex_;
    std::map<std::string, std::vector<ValueIndex>> fkIndex_;
    std::map<std::string, std::map<int, Record*>> recordLookup_;

    const TableSchema& getSchema(const std::string& t) const {
        auto it = tables_.find(t);
        if (it == tables_.end()) throw std::runtime_error("Table not found: " + t);
        return it->second;
    }
    std::size_t columnIndex(const TableSchema& s, const std::string& c) const {
        int i = s.getColumnIndex(c);
        if (i < 0) throw std::runtime_error("Column not found: " + c);
        return static_cast<std::size_t>(i);
    }

    // ---- keys --------------------------------------------------------------
    static std::vector<std::string> pkParts(const TableSchema& s, const std::vector<Value>& row) {
        std::vector<std::string> parts;
        for (std::size_t i : s.pkIndexes()) {
            if (!row[i]) throw std::logic_error("NULL in primary key");
            parts.push_back(*row[i]);
        }
        return parts;
    }
    static std::string pkKey(const TableSchema& s, const std::vector<Value>& row) { return encodeKey(pkParts(s, row)); }
    // Tuple of the FK columns arranged in the parent's PK order; false if any part is NULL
    // (a foreign key with a NULL part is not checked - SQL "MATCH SIMPLE").
    bool fkKey(const TableSchema& s, const ForeignKey& fk, const std::vector<Value>& row, std::string& out) const {
        const TableSchema& parent = getSchema(fk.refTable);
        std::vector<std::string> parts;
        for (std::size_t pi : parent.pkIndexes()) {
            const std::string& pname = parent.getColumns()[pi].name;
            std::size_t k = 0;
            while (k < fk.refColumns.size() && fk.refColumns[k] != pname) ++k;
            const Value& v = row[static_cast<std::size_t>(s.getColumnIndex(fk.columns[k]))];
            if (!v) return false;
            parts.push_back(*v);
        }
        out = encodeKey(parts);
        return true;
    }
    static std::string describeRow(const TableSchema& s, const std::vector<std::size_t>& idx, const std::vector<Value>& row) {
        std::string out;
        for (std::size_t k = 0; k < idx.size(); ++k) out += (k ? ", " : "") + show(row[idx[k]]);
        (void)s;
        return out;
    }

    // ---- index maintenance ------------------------------------------------
    void initIndexes(const std::string& table) {
        const auto& s = getSchema(table);
        for (const auto& c : s.getColumns()) indexes_[table][c.name];
        recordLookup_[table];
        pkIndex_[table];
        fkIndex_[table].assign(s.getForeignKeys().size(), ValueIndex{});
    }
    void rebuildIndexes() {
        indexes_.clear(); pkIndex_.clear(); fkIndex_.clear(); recordLookup_.clear();
        for (const auto& t : tables_) {
            initIndexes(t.first);
            for (const auto& r : data_[t.first]) indexRecord(t.first, *r);
        }
    }
    void indexRecord(const std::string& table, Record& r) {
        const auto& s = getSchema(table);
        const auto& cols = s.getColumns();
        recordLookup_[table][r.getId()] = &r;
        for (std::size_t i = 0; i < cols.size(); ++i)
            if (r.getValue(i)) indexes_[table][cols[i].name][*r.getValue(i)].insert(r.getId());
        if (!s.pkIndexes().empty()) pkIndex_[table][pkKey(s, r.getValues())].insert(r.getId());
        const auto& fks = s.getForeignKeys();
        for (std::size_t i = 0; i < fks.size(); ++i) {
            std::string k;
            if (fkKey(s, fks[i], r.getValues(), k)) fkIndex_[table][i][k].insert(r.getId());
        }
    }
    static void eraseId(ValueIndex& idx, const std::string& key, int id) {
        auto it = idx.find(key);
        if (it == idx.end()) return;
        it->second.erase(id);
        if (it->second.empty()) idx.erase(it);
    }
    void removeFromIndexes(const std::string& table, const Record& r) {
        const auto& s = getSchema(table);
        const auto& cols = s.getColumns();
        recordLookup_[table].erase(r.getId());
        for (std::size_t i = 0; i < cols.size(); ++i)
            if (r.getValue(i)) eraseId(indexes_[table][cols[i].name], *r.getValue(i), r.getId());
        if (!s.pkIndexes().empty()) eraseId(pkIndex_[table], pkKey(s, r.getValues()), r.getId());
        const auto& fks = s.getForeignKeys();
        for (std::size_t i = 0; i < fks.size(); ++i) {
            std::string k;
            if (fkKey(s, fks[i], r.getValues(), k)) eraseId(fkIndex_[table][i], k, r.getId());
        }
    }

    // ---- constraints ---------------------------------------------------------
    // Checks one (already indexed) row: PK uniqueness and that every foreign key points at a real row.
    void verifyRow(const std::string& table, const Record& r) const {
        const auto& s = getSchema(table);
        if (!s.pkIndexes().empty()) {
            auto it = pkIndex_.at(table).find(pkKey(s, r.getValues()));
            if (it != pkIndex_.at(table).end() && it->second.size() > 1)
                throw std::runtime_error("Primary key must be unique (duplicate value (" +
                                         describeRow(s, s.pkIndexes(), r.getValues()) + "))");
        }
        for (const auto& fk : s.getForeignKeys()) {
            std::string k;
            if (!fkKey(s, fk, r.getValues(), k)) continue;
            auto it = pkIndex_.at(fk.refTable).find(k);
            if (it == pkIndex_.at(fk.refTable).end() || it->second.empty()) {
                std::vector<std::size_t> idx;
                for (const auto& cn : fk.columns) idx.push_back(static_cast<std::size_t>(s.getColumnIndex(cn)));
                throw std::runtime_error("Foreign key (" + joinNames(fk.columns) + ") value (" + describeRow(s, idx, r.getValues()) +
                                         ") does not exist in " + fk.refTable + "(" + joinNames(fk.refColumns) + ")");
            }
        }
    }
    // Is the row (identified by its primary key) referenced by some foreign key?
    // Rows listed in `ignore` (same table only) don't count - used when deleting a group of rows.
    bool isReferenced(const std::string& parentTable, const std::vector<Value>& row, const std::set<int>& ignore = {}) const {
        const auto& ps = getSchema(parentTable);
        if (ps.pkIndexes().empty()) return false;
        const std::string key = pkKey(ps, row);
        for (const auto& t : tables_) {
            const auto& fks = t.second.getForeignKeys();
            for (std::size_t i = 0; i < fks.size(); ++i) {
                if (fks[i].refTable != parentTable) continue;
                const auto& idx = fkIndex_.at(t.first)[i];
                auto it = idx.find(key);
                if (it == idx.end()) continue;
                for (int id : it->second) if (t.first != parentTable || !ignore.count(id)) return true;
            }
        }
        return false;
    }
    void checkSchemaBasic(const TableSchema& s) const {
        if (s.getTableName().empty()) throw std::runtime_error("Table name cannot be empty");
        if (s.getColumns().empty()) throw std::runtime_error("A table needs at least one column");
        std::set<std::string> names;
        for (const auto& c : s.getColumns())
            if (c.name.empty() || !names.insert(c.name).second)
                throw std::runtime_error("Column names must be non-empty and unique");
    }
    // `s` may be a table that is not stored yet (addTable) or already stored (load).
    void checkForeignKeys(const TableSchema& s) const {
        for (const auto& fk : s.getForeignKeys()) {
            if (fk.columns.empty() || fk.columns.size() != fk.refColumns.size())
                throw std::runtime_error("A foreign key needs the same, non-zero number of local and referenced columns");
            const TableSchema* parent = &s;
            if (fk.refTable != s.getTableName()) {
                auto it = tables_.find(fk.refTable);
                if (it == tables_.end()) throw std::runtime_error("Referenced table does not exist: " + fk.refTable);
                parent = &it->second;
            }
            std::vector<std::string> pk = parent->pkNames();
            if (pk.empty()) throw std::runtime_error("Table '" + fk.refTable + "' has no primary key to reference");
            std::set<std::string> localSet(fk.columns.begin(), fk.columns.end()), refSet(fk.refColumns.begin(), fk.refColumns.end());
            if (localSet.size() != fk.columns.size() || refSet.size() != fk.refColumns.size())
                throw std::runtime_error("Duplicate column in foreign key");
            if (refSet != std::set<std::string>(pk.begin(), pk.end()))
                throw std::runtime_error("A foreign key must reference exactly the primary-key columns of '" + fk.refTable +
                                         "' (" + joinNames(pk) + ")");
            for (std::size_t i = 0; i < fk.columns.size(); ++i) {
                int ci = s.getColumnIndex(fk.columns[i]), pi = parent->getColumnIndex(fk.refColumns[i]);
                if (ci < 0) throw std::runtime_error("Foreign key column does not exist: " + fk.columns[i]);
                if (s.getColumns()[static_cast<std::size_t>(ci)].type != parent->getColumns()[static_cast<std::size_t>(pi)].type)
                    throw std::runtime_error("Foreign key column '" + fk.columns[i] + "' and referenced column '" + fk.refColumns[i] +
                                             "' must have the same data type");
            }
        }
    }

    // ---- searching -----------------------------------------------------------
    // Record IDs matching an optional condition. "ID" addresses the automatic record ID
    // when the table has no column with that name.
    std::vector<int> matchingIds(const std::string& t, const std::optional<Condition>& cond) const {
        const auto& s = getSchema(t);
        std::vector<int> all;
        if (!cond) {
            for (const auto& r : data_.at(t)) all.push_back(r->getId());
            return all;
        }
        int ci = s.getColumnIndex(cond->column);
        if (ci < 0) {
            if (!iequals(cond->column, "ID")) throw std::runtime_error("Column not found: " + cond->column);
            if (cond->op == Condition::IsNotNull) { for (const auto& r : data_.at(t)) all.push_back(r->getId()); return all; }
            if (cond->op == Condition::IsNull || !cond->value) return {};
            std::string key;
            if (!tryCanonicalize(DataType::INT, *cond->value, key)) return {};
            try {
                int id = std::stoi(key);
                if (recordLookup_.at(t).count(id)) return {id};
            } catch (const std::exception&) {}
            return {};
        }
        const std::size_t col = static_cast<std::size_t>(ci);
        if (cond->op != Condition::Eq) {  // NULLs are not indexed: scan
            for (const auto& r : data_.at(t))
                if (r->getValue(col).has_value() == (cond->op == Condition::IsNotNull)) all.push_back(r->getId());
            return all;
        }
        if (!cond->value) return {};  // "= NULL" never matches in SQL
        std::string key;
        if (!tryCanonicalize(s.getColumns()[col].type, *cond->value, key)) return {};
        const auto& idx = indexes_.at(t).at(cond->column);
        auto vi = idx.find(key);
        if (vi == idx.end()) return {};
        return std::vector<int>(vi->second.begin(), vi->second.end());
    }
    void eraseTableState(const std::string& name) {
        tables_.erase(name); data_.erase(name); nextIds_.erase(name);
        indexes_.erase(name); pkIndex_.erase(name); fkIndex_.erase(name); recordLookup_.erase(name);
    }

    // ---- persistence -----------------------------------------------------------
    static bool readValue(std::istream& in, Value& v) {
        in >> std::ws;
        if (in.peek() == '"') { std::string s; if (!(in >> std::quoted(s))) return false; v = s; return true; }
        std::string w;
        if (!(in >> w) || w != "NULL") return false;
        v = std::nullopt;
        return true;
    }
    void loadFile() {
        std::ifstream in(fileName_);
        if (!in || in.peek() == std::ifstream::traits_type::eof()) return;  // new database
        std::string magic;
        std::getline(in, magic);
        if (!magic.empty() && magic.back() == '\r') magic.pop_back();
        int version = magic == "SINA_DB_V4" ? 4 : magic == "SINA_DB_V3" ? 3 : magic == "SINA_DB_V2" ? 2 : 0;
        if (!version) throw std::runtime_error("unrecognized file format");
        std::size_t tableCount = 0;
        if (!(in >> tableCount)) throw std::runtime_error("missing table count");
        for (std::size_t x = 0; x < tableCount; ++x) {
            std::string name;
            std::size_t colCount = 0, fkCount = 0;
            int nextId = 0;
            in >> std::quoted(name) >> colCount;
            if (version == 4) in >> fkCount >> nextId;
            else if (version == 3) in >> nextId;
            if (!in || colCount == 0) throw std::runtime_error("bad table header");
            std::vector<Column> cols;
            std::vector<ForeignKey> fks;
            for (std::size_t i = 0; i < colCount; ++i) {
                std::string cn, ft, fc;
                int type = -1, pk = -1, nn = 0;
                if (version == 4) in >> std::quoted(cn) >> type >> pk >> nn;
                else in >> std::quoted(cn) >> type >> pk >> std::quoted(ft) >> std::quoted(fc);
                if (!in || type < 0 || type > 2 || (pk != 0 && pk != 1) || (nn != 0 && nn != 1))
                    throw std::runtime_error("bad column definition in table " + name);
                bool legacyFk = !ft.empty();  // V2/V3 per-column foreign key (always required)
                cols.emplace_back(cn, static_cast<DataType>(type), pk == 1, nn == 1 || legacyFk);
                if (legacyFk) fks.push_back({{cn}, ft, {fc}});
            }
            for (std::size_t i = 0; i < fkCount; ++i) {
                std::size_t n = 0;
                ForeignKey fk;
                in >> n;
                if (!in || n == 0 || n > colCount) throw std::runtime_error("bad foreign key in table " + name);
                fk.columns.resize(n); fk.refColumns.resize(n);
                for (auto& c : fk.columns) in >> std::quoted(c);
                in >> std::quoted(fk.refTable);
                for (auto& c : fk.refColumns) in >> std::quoted(c);
                if (!in) throw std::runtime_error("bad foreign key in table " + name);
                fks.push_back(fk);
            }
            TableSchema schema(name, cols, fks);
            checkSchemaBasic(schema);
            if (tables_.count(name)) throw std::runtime_error("duplicate table " + name);
            tables_.emplace(name, schema);
            data_[name];
            std::size_t rowCount = 0;
            in >> rowCount;
            if (!in) throw std::runtime_error("bad row count in table " + name);
            std::set<int> seen;
            int maxId = 0;
            for (std::size_t j = 0; j < rowCount; ++j) {
                int id = 0;
                in >> id;
                std::vector<Value> values(colCount);
                bool ok = static_cast<bool>(in);
                for (auto& v : values) ok = ok && readValue(in, v);
                if (!ok || id <= 0 || !seen.insert(id).second) throw std::runtime_error("bad record in table " + name);
                values = schema.canonicalRecord(values);
                data_[name].push_back(std::make_unique<Record>(id, std::move(values)));
                maxId = std::max(maxId, id);
            }
            nextIds_[name] = std::max(nextId, maxId + 1);
        }
        for (const auto& t : tables_) checkForeignKeys(t.second);
        rebuildIndexes();
        for (const auto& t : tables_)
            for (const auto& r : data_.at(t.first)) verifyRow(t.first, *r);
    }
    void load() {
        try { loadFile(); }
        catch (const std::exception& e) {
            throw std::runtime_error("Cannot load '" + fileName_ + "': " + e.what() + " (the file was left untouched)");
        }
    }

public:
    explicit Database(const std::string& n = "Sina Database", const std::string& f = "database.txt")
        : name_(n), fileName_(f) { load(); }
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    // Atomic save: write a temp file, then rename over the real file, so a crash
    // or full disk can never leave a half-written database behind.
    void save() const {
        const std::string tmp = fileName_ + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out) throw std::runtime_error("Cannot open temporary file for saving: " + tmp);
            out << "SINA_DB_V4\n" << tables_.size() << "\n";
            for (const auto& t : tables_) {
                const auto& s = t.second;
                out << std::quoted(t.first) << " " << s.getColumns().size() << " " << s.getForeignKeys().size() << " "
                    << nextIds_.at(t.first) << "\n";
                for (const auto& c : s.getColumns())
                    out << std::quoted(c.name) << " " << static_cast<int>(c.type) << " " << (c.primaryKey ? 1 : 0) << " "
                        << (c.notNull ? 1 : 0) << "\n";
                for (const auto& fk : s.getForeignKeys()) {
                    out << fk.columns.size();
                    for (const auto& c : fk.columns) out << " " << std::quoted(c);
                    out << " " << std::quoted(fk.refTable);
                    for (const auto& c : fk.refColumns) out << " " << std::quoted(c);
                    out << "\n";
                }
                out << data_.at(t.first).size() << "\n";
                for (const auto& r : data_.at(t.first)) {
                    out << r->getId();
                    for (const auto& v : r->getValues()) { out << " "; if (v) out << std::quoted(*v); else out << "NULL"; }
                    out << "\n";
                }
            }
            out.flush();
            if (!out) throw std::runtime_error("Failed while writing the database file (disk full?)");
        }
        std::error_code ec;
        std::filesystem::rename(tmp, fileName_, ec);
        if (ec) {
            std::error_code ignore;
            std::filesystem::remove(tmp, ignore);
            throw std::runtime_error("Cannot replace database file: " + ec.message());
        }
    }

    void addTable(const TableSchema& schema) {
        checkSchemaBasic(schema);
        const std::string& name = schema.getTableName();
        if (!isIdentifier(name)) throw std::runtime_error("Table name may only contain letters, digits and '_' and cannot start with a digit");
        if (tables_.count(name)) throw std::runtime_error("Table already exists: " + name);
        for (const auto& c : schema.getColumns()) {
            if (!isIdentifier(c.name)) throw std::runtime_error("Invalid column name '" + c.name + "' (letters, digits and '_' only)");
            if (iequals(c.name, "ID")) throw std::runtime_error("Column name 'ID' is reserved (every record already has an automatic ID)");
        }
        checkForeignKeys(schema);
        tables_.emplace(name, schema);
        data_[name];
        nextIds_[name] = 1;
        initIndexes(name);
        try { save(); } catch (...) { eraseTableState(name); throw; }
    }

    void dropTable(const std::string& t) {
        getSchema(t);
        for (const auto& o : tables_)
            if (o.first != t)
                for (const auto& fk : o.second.getForeignKeys())
                    if (fk.refTable == t)
                        throw std::runtime_error("Cannot drop '" + t + "': table '" + o.first + "' has a foreign key to it");
        auto schemaNode = tables_.extract(t);
        auto dataNode = data_.extract(t);
        auto idNode = nextIds_.extract(t);
        auto indexNode = indexes_.extract(t);
        auto pkNode = pkIndex_.extract(t);
        auto fkNode = fkIndex_.extract(t);
        auto lookupNode = recordLookup_.extract(t);
        try { save(); }
        catch (...) {
            tables_.insert(std::move(schemaNode)); data_.insert(std::move(dataNode)); nextIds_.insert(std::move(idNode));
            indexes_.insert(std::move(indexNode)); pkIndex_.insert(std::move(pkNode)); fkIndex_.insert(std::move(fkNode));
            recordLookup_.insert(std::move(lookupNode));
            throw;
        }
    }

    const TableSchema& getTableSchema(const std::string& t) const { return getSchema(t); }

    void showTables() const {
        std::cout << "Tables in " << name_ << ":\n";
        if (tables_.empty()) std::cout << "(none)\n";
        for (const auto& p : tables_) {
            const auto& s = p.second;
            std::cout << "- " << p.first << " (";
            const auto& cols = s.getColumns();
            for (std::size_t i = 0; i < cols.size(); ++i) {
                if (i) std::cout << ", ";
                std::cout << cols[i].name << ":" << typeName(cols[i].type);
                if (cols[i].notNull && !cols[i].primaryKey) std::cout << " NOT NULL";
            }
            std::cout << ")";
            if (!s.pkIndexes().empty()) std::cout << " PK(" << joinNames(s.pkNames()) << ")";
            for (const auto& fk : s.getForeignKeys())
                std::cout << " FK(" << joinNames(fk.columns) << ")->" << fk.refTable << "(" << joinNames(fk.refColumns) << ")";
            std::cout << " - " << data_.at(p.first).size() << " row(s)\n";
        }
    }
    std::vector<const Record*> allRecords(const std::string& t) const {
        getSchema(t);
        std::vector<const Record*> rows;
        for (const auto& r : data_.at(t)) rows.push_back(r.get());
        return rows;
    }
    void showRecords(const std::string& t, const std::vector<const Record*>& rows) const { printRecords(getSchema(t), rows); }
    void showTableData(const std::string& t) const {
        std::cout << "Table: " << t << "\n";
        showRecords(t, allRecords(t));
    }

    int insertRecord(const std::string& t, const std::vector<Value>& raw) {
        const auto& s = getSchema(t);
        auto values = s.canonicalRecord(raw);
        int id = nextIds_[t]++;
        auto rec = std::make_unique<Record>(id, std::move(values));
        Record* p = rec.get();
        data_[t].push_back(std::move(rec));
        indexRecord(t, *p);
        try { verifyRow(t, *p); save(); }
        catch (...) {  // roll back so memory and disk never diverge
            removeFromIndexes(t, *p); data_[t].pop_back(); --nextIds_[t];
            throw;
        }
        return id;
    }

    std::vector<const Record*> findRecords(const std::string& t, const std::optional<Condition>& cond) const {
        std::vector<const Record*> result;
        for (int id : matchingIds(t, cond)) result.push_back(recordLookup_.at(t).at(id));
        return result;
    }

    // UPDATE t SET setCol = newV [WHERE ...]. All-or-nothing; returns the number of matched rows.
    int updateRecords(const std::string& t, const std::string& setCol, const Value& newV, const std::optional<Condition>& cond) {
        const auto& s = getSchema(t);
        const std::size_t si = columnIndex(s, setCol);
        const Value newVal = s.canonicalValue(si, newV);
        const std::vector<int> ids = matchingIds(t, cond);
        std::vector<Record*> changed;
        for (int id : ids) {
            Record* r = recordLookup_.at(t).at(id);
            if (r->getValue(si) != newVal) changed.push_back(r);
        }
        if (changed.empty()) return static_cast<int>(ids.size());
        if (s.getColumns()[si].primaryKey)
            for (Record* r : changed)
                if (isReferenced(t, r->getValues()))
                    throw std::runtime_error("Cannot update: record ID " + std::to_string(r->getId()) + " is referenced by a foreign key");
        std::vector<std::pair<Record*, Value>> undo;
        try {
            for (Record* r : changed) {
                undo.emplace_back(r, r->getValue(si));
                removeFromIndexes(t, *r); r->setValue(si, newVal); indexRecord(t, *r);
            }
            for (Record* r : changed) verifyRow(t, *r);
            save();
        } catch (...) {
            for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
                removeFromIndexes(t, *it->first); it->first->setValue(si, it->second); indexRecord(t, *it->first);
            }
            throw;
        }
        return static_cast<int>(ids.size());
    }

    // DELETE FROM t [WHERE ...]. All-or-nothing; blocked while a row is referenced by a foreign key
    // (rows referenced only by other rows of the same deleted group are fine).
    int deleteWhere(const std::string& t, const std::optional<Condition>& cond) {
        getSchema(t);
        const std::vector<int> ids = matchingIds(t, cond);
        if (ids.empty()) return 0;
        const std::set<int> idSet(ids.begin(), ids.end());
        for (int id : ids) {
            const Record* r = recordLookup_.at(t).at(id);
            if (isReferenced(t, r->getValues(), idSet))
                throw std::runtime_error("Cannot delete: record ID " + std::to_string(id) + " is referenced by a foreign key");
        }
        auto& rows = data_[t];
        std::vector<std::unique_ptr<Record>> kept;
        std::vector<std::pair<std::size_t, std::unique_ptr<Record>>> removed;
        for (std::size_t pos = 0; pos < rows.size(); ++pos) {
            if (idSet.count(rows[pos]->getId())) { removeFromIndexes(t, *rows[pos]); removed.emplace_back(pos, std::move(rows[pos])); }
            else kept.push_back(std::move(rows[pos]));
        }
        rows = std::move(kept);
        try { save(); }
        catch (...) {
            for (auto& rm : removed) { rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(rm.first), std::move(rm.second)); indexRecord(t, *rows[rm.first]); }
            throw;
        }
        return static_cast<int>(removed.size());
    }
    bool deleteRecord(const std::string& t, int id) { return deleteWhere(t, eqCondition("ID", std::to_string(id))) > 0; }

    void showIndexes() const {
        std::cout << "Automatic indexes:\n";
        for (const auto& t : indexes_) {
            for (const auto& c : t.second)
                std::cout << t.first << "." << c.first << " -> " << c.second.size() << " distinct value(s)\n";
            if (!getSchema(t.first).pkIndexes().empty())
                std::cout << t.first << " primary key (" << joinNames(getSchema(t.first).pkNames()) << ") -> "
                          << pkIndex_.at(t.first).size() << " key(s)\n";
            const auto& fks = getSchema(t.first).getForeignKeys();
            for (std::size_t i = 0; i < fks.size(); ++i)
                std::cout << t.first << " foreign key (" << joinNames(fks[i].columns) << ") -> "
                          << fkIndex_.at(t.first)[i].size() << " distinct reference(s)\n";
        }
    }
};

// ------------------------------------------------------------------- I/O ---
std::string readLine(const std::string& prompt) {
    std::cout << prompt;
    std::string line;
    if (!std::getline(std::cin, line)) throw InputClosed{};
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
}
int readInt(const std::string& prompt) {
    while (true) {
        std::string s = readLine(prompt), canon;
        if (tryCanonicalize(DataType::INT, trim(s), canon)) {
            long long v = std::stoll(canon);
            if (v >= INT_MIN && v <= INT_MAX) return static_cast<int>(v);
        }
        std::cout << "Please enter a valid integer.\n";
    }
}
bool askYesNo(const std::string& prompt) {
    std::string a = readLine(prompt);
    return a == "y" || a == "Y";
}
// In menus the exact text NULL means SQL NULL (use SQL mode with quotes for the literal text 'NULL').
Value menuValue(const std::string& s) { return s == "NULL" ? Value{} : Value{s}; }

void createTableMenu(Database& db) {
    std::string name = readLine("Table name: ");
    int count = readInt("Number of columns: ");
    if (count < 1) { std::cout << "A table needs at least one column.\n"; return; }
    std::vector<Column> cols;
    for (int i = 1; i <= count; ++i) {
        std::string cn = readLine("Column " + std::to_string(i) + " name: ");
        int t = 0;
        while (t < 1 || t > 3) t = readInt("Type of '" + cn + "' (1=INT, 2=STRING, 3=FLOAT): ");
        bool nn = askYesNo("Is '" + cn + "' NOT NULL? (y/n): ");
        cols.emplace_back(cn, t == 1 ? DataType::INT : t == 2 ? DataType::STRING : DataType::FLOAT, false, nn);
    }
    std::cout << "Columns:\n";
    for (std::size_t i = 0; i < cols.size(); ++i) std::cout << i + 1 << ". " << cols[i].name << "\n";
    for (const auto& part : splitCsv(readLine("Primary-key column numbers, comma-separated (e.g. 1 or 1,2; empty = none): "))) {
        std::string canon;
        if (!tryCanonicalize(DataType::INT, part, canon) || std::stoll(canon) < 1 || std::stoll(canon) > count) {
            std::cout << "Invalid selection '" << part << "'.\n";
            return;
        }
        cols[static_cast<std::size_t>(std::stoll(canon) - 1)].primaryKey = true;
    }
    std::vector<ForeignKey> fks;
    int fkCount = readInt("Number of foreign keys (0 = none): ");
    for (int i = 1; i <= fkCount; ++i) {
        ForeignKey fk;
        fk.columns = splitCsv(readLine("FK " + std::to_string(i) + ": columns in this table (comma-separated names): "));
        fk.refTable = readLine("FK " + std::to_string(i) + ": referenced table (may be this table): ");
        fk.refColumns = splitCsv(readLine("FK " + std::to_string(i) + ": referenced columns (its primary key, comma-separated): "));
        fks.push_back(fk);
    }
    db.addTable(TableSchema(name, cols, fks));
    std::cout << "Table '" << name << "' created and saved.\n";
}
void insertMenu(Database& db) {
    std::string t = readLine("Table name: ");
    const auto& s = db.getTableSchema(t);
    std::vector<Value> values;
    for (std::size_t i = 0; i < s.getColumns().size(); ++i) {
        const auto& c = s.getColumns()[i];
        values.push_back(menuValue(readLine(c.name + " (" + typeName(c.type) + (s.isNullable(i) ? ", NULL allowed" : "") + "): ")));
    }
    std::cout << "Record inserted with ID " << db.insertRecord(t, values) << " and saved.\n";
}
void findMenu(Database& db) {
    std::string t = readLine("Table name: "), c = readLine("Column to search (or ID): "), v = readLine("Value (NULL = IS NULL): ");
    db.showRecords(t, db.findRecords(t, eqCondition(c, menuValue(v))));
}
void updateMenu(Database& db) {
    std::string t = readLine("Table name: "), c = readLine("Column to update: ");
    std::string oldV = readLine("Old value (empty line = ALL rows, NULL = IS NULL): "), newV = readLine("New value (NULL allowed): ");
    std::optional<Condition> cond;
    if (!oldV.empty()) cond = eqCondition(c, menuValue(oldV));
    else if (!askYesNo("Really update ALL rows? (y/n): ")) { std::cout << "Cancelled.\n"; return; }
    std::cout << "Updated " << db.updateRecords(t, c, menuValue(newV), cond) << " record(s).\n";
}
void deleteMenu(Database& db) {
    std::string t = readLine("Table name: ");
    int id = readInt("Record ID to delete: ");
    std::cout << (db.deleteRecord(t, id) ? "Record deleted.\n" : "No record with that ID.\n");
}
void dropMenu(Database& db) {
    std::string t = readLine("Table to drop: ");
    if (iequals(readLine("This deletes the table and ALL its data. Type 'yes' to confirm: "), "yes")) {
        db.dropTable(t);
        std::cout << "Table '" << t << "' dropped.\n";
    } else std::cout << "Cancelled.\n";
}

// ------------------------------------------------------------ mini SQL ---
struct Token {
    enum Kind { Word, Str, Sym } kind;
    std::string text;
};

std::vector<Token> tokenize(const std::string& q) {
    static const std::string symbols = "(),=*;";
    std::vector<Token> out;
    std::size_t i = 0;
    while (i < q.size()) {
        char ch = q[i];
        if (isSpaceChar(ch)) { ++i; continue; }
        if (ch == '\'') {  // string literal; '' is an escaped quote
            std::string s;
            bool closed = false;
            ++i;
            while (i < q.size()) {
                if (q[i] == '\'') {
                    if (i + 1 < q.size() && q[i + 1] == '\'') { s += '\''; i += 2; continue; }
                    closed = true; ++i; break;
                }
                s += q[i++];
            }
            if (!closed) throw std::runtime_error("Unterminated string literal");
            out.push_back({Token::Str, s});
        } else if (symbols.find(ch) != std::string::npos) {
            out.push_back({Token::Sym, std::string(1, ch)});
            ++i;
        } else {
            std::size_t j = i;
            while (j < q.size() && !isSpaceChar(q[j]) && symbols.find(q[j]) == std::string::npos && q[j] != '\'') ++j;
            out.push_back({Token::Word, q.substr(i, j - i)});
            i = j;
        }
    }
    return out;
}

class SqlParser {
    std::vector<Token> t_;
    std::size_t p_ = 0;
public:
    explicit SqlParser(std::vector<Token> t) : t_(std::move(t)) {}
    bool atEnd() const { return p_ >= t_.size(); }
    bool acceptKeyword(const char* kw) {
        if (!atEnd() && t_[p_].kind == Token::Word && iequals(t_[p_].text, kw)) { ++p_; return true; }
        return false;
    }
    void expectKeyword(const char* kw) { if (!acceptKeyword(kw)) throw std::runtime_error(std::string("Expected ") + kw); }
    bool acceptSymbol(char c) {
        if (!atEnd() && t_[p_].kind == Token::Sym && t_[p_].text[0] == c) { ++p_; return true; }
        return false;
    }
    void expectSymbol(char c) { if (!acceptSymbol(c)) throw std::runtime_error(std::string("Expected '") + c + "'"); }
    std::string identifier() {
        if (atEnd() || t_[p_].kind != Token::Word) throw std::runtime_error("Expected a name");
        return t_[p_++].text;
    }
    // A literal: 'text', a bare word/number, or the keyword NULL (quoted 'NULL' is plain text).
    Value value() {
        if (atEnd() || t_[p_].kind == Token::Sym) throw std::runtime_error("Expected a value");
        const Token& tk = t_[p_++];
        if (tk.kind == Token::Word && iequals(tk.text, "NULL")) return std::nullopt;
        return tk.text;
    }
    std::optional<Condition> where() {
        if (!acceptKeyword("WHERE")) return std::nullopt;
        Condition c;
        c.column = identifier();
        if (acceptKeyword("IS")) {
            c.op = acceptKeyword("NOT") ? Condition::IsNotNull : Condition::IsNull;
            expectKeyword("NULL");
        } else {
            expectSymbol('=');
            c.op = Condition::Eq;
            c.value = value();
        }
        return c;
    }
    void finish() {
        acceptSymbol(';');
        if (!atEnd()) throw std::runtime_error("Unexpected text after end of statement: " + t_[p_].text);
    }
};

void executeSql(Database& db, const std::string& query) {
    SqlParser p(tokenize(query));
    if (p.acceptKeyword("SELECT")) {
        p.expectSymbol('*'); p.expectKeyword("FROM");
        std::string t = p.identifier();
        auto cond = p.where();
        p.finish();
        if (cond) db.showRecords(t, db.findRecords(t, cond));
        else db.showTableData(t);
    } else if (p.acceptKeyword("INSERT")) {
        p.expectKeyword("INTO");
        std::string t = p.identifier();
        p.expectKeyword("VALUES"); p.expectSymbol('(');
        std::vector<Value> vals;
        if (!p.acceptSymbol(')')) {
            do { vals.push_back(p.value()); } while (p.acceptSymbol(','));
            p.expectSymbol(')');
        }
        p.finish();
        std::cout << "Inserted. ID=" << db.insertRecord(t, vals) << "\n";
    } else if (p.acceptKeyword("UPDATE")) {
        std::string t = p.identifier();
        p.expectKeyword("SET");
        std::string sc = p.identifier(); p.expectSymbol('=');
        Value nv = p.value();
        auto cond = p.where();
        p.finish();
        std::cout << "Updated " << db.updateRecords(t, sc, nv, cond) << " row(s).\n";
    } else if (p.acceptKeyword("DELETE")) {
        p.expectKeyword("FROM");
        std::string t = p.identifier();
        auto cond = p.where();
        p.finish();
        std::cout << "Deleted " << db.deleteWhere(t, cond) << " row(s).\n";
    } else if (p.acceptKeyword("DROP")) {
        p.expectKeyword("TABLE");
        std::string t = p.identifier(); p.finish();
        db.dropTable(t);
        std::cout << "Table dropped.\n";
    } else if (p.acceptKeyword("SHOW")) {
        p.expectKeyword("TABLES"); p.finish();
        db.showTables();
    } else throw std::runtime_error("Unsupported SQL syntax. See examples above.");
}

void sqlMenu(Database& db) {
    std::cout << "Simple SQL mode. Examples:\n"
              << "  SELECT * FROM Students [WHERE Age = 21 | WHERE Email IS [NOT] NULL]\n"
              << "  INSERT INTO Students VALUES ('Sina', 21, NULL)\n"
              << "  UPDATE Students SET Age = 22 [WHERE Name = 'Sina']\n"
              << "  DELETE FROM Students [WHERE ID = 1]\n"
              << "  DROP TABLE Students     |     SHOW TABLES\n"
              << "UPDATE / DELETE without WHERE affect ALL rows. Empty line or 'exit' returns to the menu.\n";
    while (true) {
        std::string q = trim(readLine("SQL> "));
        if (q.empty() || iequals(q, "exit")) return;
        try { executeSql(db, q); }
        catch (const std::exception& e) { std::cout << "SQL Error: " << e.what() << "\n"; }
    }
}

void printMenu() {
    std::cout << "\n===== Sina Database =====\n"
              << "1. Create table\n2. Show tables\n3. Show table data\n4. Insert record\n"
              << "5. Find records\n6. Update records\n7. Delete record\n"
              << "8. SQL mode\n9. Show indexes\n10. Drop table\n0. Exit\n";
}

int main() {
    try {
        Database db("Sina Database", "database.txt");
        std::cout << "Database loaded. Changes are saved automatically to database.txt.\n";
        while (true) {
            printMenu();
            int choice = readInt("Choose: ");
            if (choice == 0) break;
            try {
                switch (choice) {
                    case 1: createTableMenu(db); break;
                    case 2: db.showTables(); break;
                    case 3: db.showTableData(readLine("Table name: ")); break;
                    case 4: insertMenu(db); break;
                    case 5: findMenu(db); break;
                    case 6: updateMenu(db); break;
                    case 7: deleteMenu(db); break;
                    case 8: sqlMenu(db); break;
                    case 9: db.showIndexes(); break;
                    case 10: dropMenu(db); break;
                    default: std::cout << "Invalid choice.\n";
                }
            } catch (const std::exception& e) { std::cout << "Error: " << e.what() << "\n"; }
        }
        std::cout << "Goodbye! Data is stored in database.txt.\n";
    } catch (const InputClosed&) {
        std::cout << "\nInput closed. Goodbye! (all changes were already saved)\n";
    } catch (const std::exception& e) {
        std::cerr << "Fatal error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
