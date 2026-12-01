#include <gcc-plugin.h>
#include <plugin-version.h>
#include <tree.h>
#include <tree-pass.h>
#include <context.h>
#include <function.h>
#include <stor-layout.h>
#include <stringpool.h>
#include <cgraph.h>
#include <gimple.h>
#include <gimple-iterator.h>
#include <gimple-walk.h>
#include <diagnostic-core.h>
#include <ggc.h>
#include <gtype-desc.h>

import std;

bool cover_is_rewrite_target(std::string mangled);
bool cover_is_internal_name(std::string const& mangled);

// Section holding the records, must be a valid C identifier for the linker to delimit it
static constexpr const char* SITE_SECTION = "cover_sites";
static constexpr std::string_view SITE_PREFIX = "COVER_site_";

// Relevant locations as "file:line", the file absolute and normalized
static std::unordered_set<std::string> relevant;
static bool have_report = false;

/* struct { unsigned char hit; unsigned int line; const char* file; }
   Must match cover_coverage::Site in Templates/Coverage.cpp */
static tree site_type = NULL_TREE;
static tree site_hit, site_line, site_file;

// The fields are reachable through site_type, so rooting the type keeps them alive as well
static const ggc_root_tab coverage_roots[] = {
    {&site_type, 1, sizeof(site_type), &gt_ggc_mx_tree_node, &gt_pch_nx_tree_node},
    LAST_GGC_ROOT_TAB,
};

// One record per location and unit. Not GC roots: the varpool keeps the records, they are never removed
static std::map<std::string, tree> sites;

static tree make_field(const char* name, tree type, tree chain) {
    tree field = build_decl(BUILTINS_LOCATION, FIELD_DECL, get_identifier(name), type);
    DECL_CHAIN(field) = chain;
    return field;
}

static void build_site_type() {
    tree const_str = build_pointer_type(build_qualified_type(char_type_node, TYPE_QUAL_CONST));
    // finish_builtin_struct takes the fields in reverse order
    site_hit = make_field("hit", unsigned_char_type_node, NULL_TREE);
    site_line = make_field("line", unsigned_type_node, site_hit);
    site_file = make_field("file", const_str, site_line);
    site_type = make_node(RECORD_TYPE);
    finish_builtin_struct(site_type, "cover_site", site_file, NULL_TREE);
}

static tree create_site(std::string const& file, int line) {
    if (!site_type) build_site_type();

    // Internal to this unit, so the name only has to be unique here
    tree id = get_identifier((std::string(SITE_PREFIX) + std::to_string(sites.size())).c_str());
    tree var = build_decl(UNKNOWN_LOCATION, VAR_DECL, id, site_type);
    TREE_STATIC(var) = 1;
    TREE_PUBLIC(var) = 0;
    DECL_ARTIFICIAL(var) = 1;
    DECL_IGNORED_P(var) = 1;
    TREE_USED(var) = 1;
    // Only read through the section symbols: Keeps the record when nothing marks it anymore (e.g. the code was
    // optimized out), and keeps the stores marking it from being dropped as ones to a write-only variable
    DECL_PRESERVE_P(var) = 1;
    SET_DECL_ASSEMBLER_NAME(var, id);
    // The runtime walks the section as an array, so no record may be aligned beyond its natural alignment
    SET_DECL_ALIGN(var, TYPE_ALIGN(site_type));
    DECL_USER_ALIGN(var) = 1;
    set_decl_section_name(var, SITE_SECTION);

    tree init = build_constructor_va(site_type, 3,
        site_hit, build_int_cst(unsigned_char_type_node, 0),
        site_line, build_int_cst(unsigned_type_node, line),
        site_file, build_string_literal(file.c_str()));
    TREE_CONSTANT(init) = 1;
    TREE_STATIC(init) = 1;
    DECL_INITIAL(var) = init;

    varpool_node::finalize_decl(var);
    return var;
}

// File names as GCC has them are relative to the working directory, those of the report are absolute.
// Symlinks are resolved as far as the path exists, as the wrapper does for the report (canonicalFile)
static std::string const& normalized_file(const char* file) {
    static std::map<std::string, std::string> cache;
    auto [it, inserted] = cache.try_emplace(file);
    if (inserted) {
        std::error_code ec;
        std::filesystem::path const absolute = std::filesystem::absolute(file, ec);
        std::filesystem::path const canonical = std::filesystem::weakly_canonical(absolute, ec);
        it->second = (ec ? absolute.lexically_normal() : canonical).string();
    }
    return it->second;
}

bool cover_is_coverage_site(tree decl) {
    if (!VAR_P(decl) || !DECL_ARTIFICIAL(decl) || !DECL_NAME(decl)) return false;
    return std::string_view(IDENTIFIER_POINTER(DECL_NAME(decl))).starts_with(SITE_PREFIX);
}

// Key of the relevant location loc is on, if it is on one
static std::optional<std::string> relevant_key(location_t loc) {
    if (!have_report) return std::nullopt;
    expanded_location xloc = expand_location(loc);
    if (!xloc.file || xloc.line <= 0) return std::nullopt;

    std::string key = normalized_file(xloc.file) + ":" + std::to_string(xloc.line);
    if (!relevant.contains(key)) return std::nullopt;
    return key;
}

bool cover_is_relevant_location(location_t loc) { return relevant_key(loc).has_value(); }

// Append a store marking loc as reached to seq if loc is a relevant location. Returns whether it did
bool cover_add_coverage_mark(gimple_seq* seq, location_t loc) {
    std::optional<std::string> key = relevant_key(loc);
    if (!key) return false;

    tree& var = sites[*key];
    if (!var) {
        expanded_location xloc = expand_location(loc);
        var = create_site(normalized_file(xloc.file), xloc.line);
    }

    tree hit = build3(COMPONENT_REF, unsigned_char_type_node, var, site_hit, NULL_TREE);
    // A plain store suffices: All threads store the same value, and the runtime only reads at exit
    gassign* mark = gimple_build_assign(hit, build_int_cst(unsigned_char_type_node, 1));
    gimple_set_location(mark, loc);
    gimple_seq_add_stmt(seq, mark);
    return true;
}

// Mark calls to wrapped functions and returns. Memory accesses are marked by InstrumentMemory, along with their instrumentation
static tree mark_stmt(gimple_stmt_iterator* gsi, bool* handled_ops, struct walk_stmt_info*) {
    gimple* stmt = gsi_stmt(*gsi);
    if (gcall* call = dyn_cast<gcall*>(stmt)) {
        tree callee = gimple_call_fndecl(call);
        if (!callee || !cover_is_rewrite_target(IDENTIFIER_POINTER(DECL_ASSEMBLER_NAME(callee)))) return NULL_TREE;
    } else if (gimple_code(stmt) != GIMPLE_RETURN) {
        return NULL_TREE; // Not handled, so the walk descends into nested statements
    }

    // Ahead of the statement: A call may not return, e.g. if a contract terminates the program
    gimple_seq seq = NULL;
    if (cover_add_coverage_mark(&seq, gimple_location(stmt))) gsi_insert_seq_before(gsi, seq, GSI_SAME_STMT);
    *handled_ops = true;
    return NULL_TREE;
}

namespace {

const pass_data marks_pass_data = {
    GIMPLE_PASS,
    "cover_coverage_marks",
    OPTGROUP_NONE,
    TV_NONE,
    PROP_gimple_any,
    0,
    0,
    0,
    0,
};

/* Ahead of lowering, as that merges the returns of a function into one, losing their locations */
struct marks_pass : gimple_opt_pass {
    marks_pass(gcc::context* ctxt) : gimple_opt_pass(marks_pass_data, ctxt) {}

    bool gate(function*) override { return have_report; }

    unsigned int execute(function* fun) override {
        tree asm_id = DECL_ASSEMBLER_NAME(fun->decl);
        if (!asm_id || cover_is_internal_name(IDENTIFIER_POINTER(asm_id))) return 0;

        gimple_seq body = gimple_body(fun->decl);
        struct walk_stmt_info wi;
        std::memset(&wi, 0, sizeof(wi));
        walk_gimple_seq_mod(&body, mark_stmt, NULL, &wi);
        gimple_set_body(fun->decl, body);
        return 0;
    }
};

} // namespace

// Lines of "file\tline\ttype", as written by the wrapper
static void load_report(std::string const& path) {
    std::ifstream in(path);
    if (!in) {
        error("CoVerStdCXXBackend: cannot open coverage references %s", path.c_str());
        return;
    }
    have_report = true;
    for (std::string line; std::getline(in, line);) {
        std::size_t const file_end = line.find('\t');
        if (file_end == std::string::npos) continue;
        std::size_t const line_end = line.find('\t', file_end + 1);
        relevant.insert(line.substr(0, file_end) + ":" + line.substr(file_end + 1, line_end - file_end - 1));
    }
}

void setup_coverage_pass(struct plugin_name_args* plugin_info, std::string refs_file) {
    if (refs_file.empty()) return; // Without a static analysis report, there are no relevant locations
    load_report(refs_file);

    register_callback(plugin_info->base_name, PLUGIN_REGISTER_GGC_ROOTS, NULL, const_cast<ggc_root_tab*>(coverage_roots));

    struct register_pass_info pass_info;
    pass_info.pass = new marks_pass(g);
    pass_info.reference_pass_name = "lower";
    pass_info.ref_pass_instance_number = 1;
    pass_info.pos_op = PASS_POS_INSERT_BEFORE;
    register_callback(plugin_info->base_name, PLUGIN_PASS_MANAGER_SETUP, NULL, &pass_info);
}
