#pragma once
#include "lang/hir/hir.hpp"

namespace lang::sema {
// A supplied configuration must match Project's target. Omitting it uses the
// manifest's word_bits. The native-only checker rejects a Python backend with
// E_CAPABILITY_UNAVAILABLE.
using CheckConfig = hir::Config;
struct FrontCache;
// Static T07 checking; this result does not grant permission to generate code.
PhaseResult<hir::HirModule>
    check_types(std::shared_ptr<const modules::ResolvedProject>,
                std::optional<CheckConfig> = {}, std::stop_token = {}, FrontCache * = nullptr);
PhaseResult<hir::HirModule>
check_types(const PhaseResult<modules::ResolvedProject> &,
            std::optional<CheckConfig> = {}, std::stop_token = {}, FrontCache * = nullptr);
PhaseResult<hir::VerifiedHirModule>
    check_project(std::shared_ptr<const modules::ResolvedProject>,
                  std::optional<CheckConfig> = {}, std::stop_token = {},
                  hir::VerifyMode = hir::VerifyMode::backend);
// This overload preserves failed/recovered/cancelled resolve results. A value
// carried by a failed phase is not permission to enter the checker.
PhaseResult<hir::VerifiedHirModule>
check_project(const PhaseResult<modules::ResolvedProject> &,
              std::optional<CheckConfig> = {}, std::stop_token = {},
              hir::VerifyMode = hir::VerifyMode::backend);
} // namespace lang::sema
