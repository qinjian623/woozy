#include "lang/modules/resolve.hpp"
#include <algorithm>
#include <cstdlib>
#include <set>
#include <fstream>
#include <iostream>
#include <unistd.h>
using namespace lang;
namespace fs = std::filesystem;
void require(bool b, const char *m) {
  if (!b)
    throw std::runtime_error(m);
}
void write(const fs::path &p, const std::string &s) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p);
  f << s;
  require(bool(f), "write");
}
bool code(const auto &r, const std::string &c) {
  for (auto &d : r.diagnostics)
    if (d.code == c)
      return true;
  return false;
}
std::string replaced(std::string text, const std::string &from, const std::string &to) {
  auto pos = text.find(from);
  require(pos != text.npos, ("missing mutation target: " + from).c_str());
  text.replace(pos, from.size(), to);
  return text;
}
constexpr auto c_bundle = R"({
  "schema_version": 2,
  "contract": "compiler-dev/1",
  "abi": "c",
  "target": "x86_64-linux-gnu",
  "requires_hosted": false,
  "modules": [
    {"logical_path": "ffi", "provider": "native_library", "library": ""},
    {"logical_path": "secret", "provider": "native_library", "library": ""}
  ],
  "types": [],
  "callables": [
    {"id": "ffi.run", "module": "ffi", "name": "run", "symbol": "ffi_run",
     "parameters": [{"name": "n", "type": "i32"}],
     "result": {"type": "Unit", "ownership": "unit"}}
  ]
})";
constexpr auto native_dependency = R"([dependencies.ffi]
kind="native"
binding="binding.json"
libraries=[]
)";

void json_key_tests(const fs::path &root) {
  using namespace modules;
  const std::string original = c_bundle;
  write(root / "lang.toml", std::string(R"(schema_version=1
[package]
name="main"
source_root="src"
entry="app"
)") + native_dependency);
  write(root / "src/main.wz", "package main; import \"ffi\"; func main() { ffi.run(1); }");
  SourceManager sm;
  auto load = [&](const std::string &text) {
    write(root / "binding.json", text);
    return load_project({root / "lang.toml", {}, {}}, sm);
  };
  size_t positive = 0, negative = 0;
  auto good = [&](const std::string &text) {
    auto p = load(text);
    require(p.success(), "legal JSON key/value rejected");
    require(resolve_project(std::make_shared<const Project>(*p.value)).success(), "legal JSON key/value names rejected");
    ++positive;
    return *p.value;
  };
  auto bad = [&](const std::string &text, const std::string &key) {
    auto p = load(text);
    require(!p.success() && p.exit_code() == ExitCode::source_error && code(p, "E_BINDING_INVALID"), "invalid JSON key accepted");
    require(!p.value || (p.value->c_bindings.empty() && p.value->c_callables.empty()), "invalid key published binding declarations");
    auto begin = text.find(key);
    require(begin != text.npos, "bad key test range");
    bool exact = false;
    for (const auto &d : p.diagnostics)
      if (d.code == "E_BINDING_INVALID" && d.primary && d.phase == "resolve") {
        const auto &s = *d.primary;
        exact |= sm.get(s.snapshot)->path == fs::canonical(root / "binding.json").string() &&
                 s.begin_byte == begin && s.end_byte == begin + key.size();
      }
    require(exact, "JSON key diagnostic must cover the original encoded key");
    ++negative;
  };
  good(original);
  good(replaced(original, R"("contract":)", R"("contr\u0061ct":)"));
  good(replaced(original, R"("ownership":)", R"("ownersh\u0069p":)"));
  good(replaced(original, R"("parameters":)", R"("param\u0065ters":)"));
  for (auto field : {"schema_version", "contract", "provider", "logical_path",
                     "symbol", "type", "parameters", "ownership"}) {
    auto key = std::string("\"") + field + "\\u0000hidden\"";
    bad(replaced(original, std::string("\"") + field + "\":", key + ":"), key);
  }
  bad(replaced(original, R"("contract": "compiler-dev/1")",
               R"("contract": "compiler-dev/1", "contract\u0000hidden": "compiler-dev/1")"),
      R"("contract\u0000hidden")");
  bad(replaced(original, R"("ownership": "unit")",
               R"("ownership": "unit", "ownership\u0000hidden": "unit")"),
      R"("ownership\u0000hidden")");
  bad(replaced(original, "{", R"({"\u0000extra": 0,)"), R"("\u0000extra")");
  bad(replaced(original, R"("contract": "compiler-dev/1")",
               R"("contract": "compiler-dev/1", "contr\u0061ct": "compiler-dev/1")"),
      R"("contr\u0061ct")");
  std::cout << "JSON keys: " << positive << " legal controls, " << negative << " invalid keys with exact spans\n";
}
int main() {
  auto pattern = (fs::temp_directory_path() / "lang-project-test-XXXXXX").string();
  auto unique = mkdtemp(pattern.data());
  require(unique != nullptr, "create unique temporary project");
  fs::path root(unique);
  try {
    const auto manifest = std::string(R"(schema_version=1
[package]
name="demo"
source_root="src"
entry="app"
[dependencies.geo]
kind="source"
path="vendor/geo"
[dependencies.alias]
kind="source"
path="vendor/geo"
)") + native_dependency;
    write(root / "lang.toml", manifest);
    write(root / "src/a.wz",
          "package demo; import \"geo\"; import \"alias\"; import \"ffi\" as p; "
          "pub func main() {}\n");
    write(root / "src/b.wz", "package demo; pub const N = 1;\n");
    write(root / "vendor/geo/lang.toml",
          "schema_version=1\n[package]\nname=\"geometry\"\nsource_root="
          "\"lib\"\nentry=\"app\"\n");
    write(root / "vendor/geo/lib/g.wz",
          "package geometry; pub func area() {}\n");
    write(root / "binding.json", c_bundle);
    modules::ProjectOptions opts{root / "lang.toml", {}, {}};
    SourceManager sm;
    auto r = modules::load_project(opts, sm);
    if (!r.success()) {
      for (auto &d : r.diagnostics)
        std::cerr << d.message << '\n';
    }
    require(r.success(), "valid project");
    require(r.value->modules.size() == 3, "canonical dedup / bundle isolation");
    auto &app = r.value->module(r.value->entry);
    require(app.files.size() == 2 && app.imports.size() == 3, "files/imports");
    require(app.imports[0].target == app.imports[1].target, "alias dedup");
    auto &ffi = r.value->module(app.imports[2].target);
    require(ffi.foreign_exports.size() == 1 &&
                ffi.foreign_exports.front().name == "run",
            "C foreign export");
    require(r.value->c_bindings.size() == 1 && r.value->c_bindings[0].json == c_bundle,
            "raw binding");
    require(sm.get(app.imports[0].span.snapshot)->path.ends_with("a.wz"),
            "source snapshot");
    require(app.files[1]->tokens[3].spelling == "pub", "pub retained in AST");
    auto run = [&](const std::string &source) {
      write(root / "src/a.wz", source);
      return modules::load_project(opts, sm);
    };
    auto bad = run("package demo; import \"app//bad\"; func main() {}");
    require(!bad.success() && code(bad, "E_IMPORT_PATH") &&
                bad.exit_code() == ExitCode::source_error,
            "bad logical path");
    auto mismatch = run("package other; func main() {}");
    require(!mismatch.success() && code(mismatch, "E_PACKAGE_MISMATCH"),
            "package mismatch");
    write(root / "src/sub/s.wz", "package sub; import \"app\"; func f() {}");
    auto loop = run("package demo; import \"app/sub\"; func main() {}");
    require(!loop.success() && code(loop, "E_IMPORT_CYCLE"), "loop");
    bool related = false;
    for (auto &d : loop.diagnostics)
      if (d.code == "E_IMPORT_CYCLE") {
        related = !d.related.empty();
        require(d.message.find("app -> app/sub -> app") != std::string::npos,
                "full cycle");
      }
    require(related, "loop related locations");
    auto missing = run("package demo; import \"app/missing\"; func main() {}");
    require(!missing.success() &&
                missing.exit_code() == ExitCode::environment_error,
            "missing file classification");
    auto undeclared = run("package demo; import \"secret\"; func main() {}");
    require(!undeclared.success() && code(undeclared, "E_IMPORT_NOT_FOUND"),
            "bundle must not open undeclared modules");
    auto bundled_std = run("package demo; import \"std/os\"; func main() {}");
    require(bundled_std.success() && std::any_of(bundled_std.value->modules.begin(), bundled_std.value->modules.end(),
                [](const auto &module) { return module.logical_path == "std/os" && !module.binding; }),
            "bundled source std is available without explicit configuration");
    auto no_std = run("package demo; import \"std/missing_module\"; func main() {}");
    require(!no_std.success() && code(no_std, "E_IMPORT_NOT_FOUND"),
            "an absent bundled std module still fails");
    write(root / "stdlib/io/io.wz", "package io; pub func print() {}");
    opts.std_source_root = root / "stdlib";
    auto with_std = run("package demo; import \"std/io\"; func main() {}");
    require(with_std.success() && with_std.value->modules.size() == 2,
            "std source");
    opts.std_source_root.reset();
    write(root / "vendor/geo/lib/g.wz",
          "package geometry; import \"app\"; pub func area() {}");
    auto dep_loop = run("package demo; import \"geo\"; func main() {}");
    require(!dep_loop.success() && code(dep_loop, "E_IMPORT_CYCLE"),
            "dependency app uses dependency source_root");
    write(root / "vendor/geo/lib/g.wz",
          "package geometry; pub func area() {}");
    auto bundle_text = r.value->c_bindings.front().json;
    write(root / "lang.toml", manifest + "[build]\nbackend=\"python\"\n");
    auto legacy_backend = modules::load_project(opts, sm);
    require(!legacy_backend.success() && code(legacy_backend, "E_CAPABILITY_UNAVAILABLE"),
            "legacy backend must be rejected");
    write(root / "lang.toml", manifest + "[dependencies.py]\nkind=\"python\"\n"
                                         "binding=\"unused.json\"\nhost_package=\"host\"\n");
    auto legacy_dep = modules::load_project(opts, sm);
    require(!legacy_dep.success() && code(legacy_dep, "E_CAPABILITY_UNAVAILABLE"),
            "legacy Python dependency must be rejected before loading it");
    write(root / "lang.toml", manifest);
    fs::remove(root / "binding.json");
    auto absent_file = run("package demo; import \"ffi\"; func main() {}");
    require(!absent_file.success() &&
                absent_file.exit_code() == ExitCode::environment_error,
            "missing bundle file");
    write(root / "binding.json", "{bad");
    auto malformed = run("package demo; import \"ffi\"; func main() {}");
    require(!malformed.success() && code(malformed, "E_BINDING_INVALID") &&
                malformed.exit_code() == ExitCode::source_error,
            "bad JSON classification");
    write(root / "binding.json", bundle_text);
    auto nul_bundle = bundle_text;
    auto logical_name = nul_bundle.find("\"logical_path\": \"ffi\"");
    require(logical_name != std::string::npos, "fixture module name");
    nul_bundle.replace(logical_name, std::string("\"logical_path\": \"ffi\"").size(),
                       R"("logical_path": "ffi\u0000hidden")");
    write(root / "binding.json", nul_bundle);
    auto nul = run("package demo; import \"ffi\"; func main() {}");
    require(!nul.success() && code(nul, "E_BINDING_INVALID"), "embedded NUL must not truncate module name");
    write(root / "binding.json", bundle_text);
    auto again = run("package demo; import \"geo\"; import \"alias\"; import "
                     "\"ffi\" as p; pub func main() {}\n");
    require(again.success(), "reload");
    for (size_t i = 0; i < r.value->modules.size(); ++i)
      require(r.value->modules[i].identity ==
                      again.value->modules[i].identity &&
                  again.value->modules[i].id.value == i,
              "deterministic module ids");
    auto rendered = diagnostic_json(sm, "test", "test", missing.status(),
                                    missing.diagnostics);
    require(rendered.find("a.wz") != std::string::npos,
            "format original location");
    auto syntax = run("package demo; func (");
    require(!syntax.success() && syntax.exit_code() == ExitCode::source_error,
            "syntax");
    std::stop_source cancel;
    cancel.request_stop();
    auto stopped = modules::load_project(opts, sm, cancel.get_token());
    require(stopped.exit_code() == ExitCode::cancelled, "cancel");
    write(root / "lang.toml", R"(schema_version=1
[package]
name="demo"
source_root="src\u0000hidden"
entry="app"
)");
    auto nul_path = modules::load_project(opts, sm);
    require(!nul_path.success() && code(nul_path, "E_MANIFEST_INVALID"), "NUL path accepted");
    json_key_tests(root / "json-keys");
    std::cout << "passed: temporary projects, sorted files, source manifest, "
                 "dedup, pub AST, JSON exports, graph cycle, invalid path, "
                 "package mismatch, missing file, undeclared dependency, "
                 "JSON/syntax errors, cancel\n";
    fs::remove_all(root);
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << " (fixture " << root << ")\n";
    return 1;
  }
}
