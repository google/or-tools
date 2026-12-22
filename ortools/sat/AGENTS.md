# CP-SAT (`ortools/sat`) Agent Guidelines

These guidelines apply to changes in `ortools/sat/` (and companion MIP-presolve
files in `ortools/linear_solver/proto_solver/` and `ortools/util/`). Treat
coding-style points as strong defaults rather than rigid rules—use judgment when
an edge case calls for an exception, and optimize for **clarity, simplicity, and
minimal diffs** over defensiveness or clever abstractions.

## 1. API Design & Simplicity (Anti-Over-Engineering)

-   **One responsibility per function or constructor.** Do not combine two
    unrelated operations, add optional out-parameters to piggyback extra work
    (e.g., `bool Check(..., Output* out = nullptr)`), or stack setup steps into
    a constructor. Split into focused functions or explicit method calls.
-   **No one-liner wrappers, single-caller helpers, or forwarding indirection.**
    Inline single-use helpers unless extracting a function meaningfully
    clarifies non-trivial logic. Do not hoist single-use constants to class
    scope—keep them at the top of the function that uses them.
-   **No speculative overloads or parallel APIs.** Update existing callers (and
    tests) instead of adding overload variants. When replacing an option or API,
    delete the old one rather than maintaining two paths. Remove unused
    parameters, unused return values, and always-populated `std::optional`s.
-   **Prefer clean value-oriented C++ APIs:**
    -   Return values directly instead of using pointer out-parameters.
    -   Prefer immutable structs/classes initialized at construction over
        setters.
    -   Accept and return `absl::Span<const T>` instead of
        `const std::vector<T>&`.
    -   Avoid templates when a small copy (e.g., `absl::Span<double>`) keeps the
        API decoupled from specific container types.
    -   Declare non-trivial helper classes in `.h` rather than hiding them
        inside `.cc` so reviewers can read the interface in one place.

## 2. Trust CP-SAT Invariants & Avoid Over-Defensive Code

-   **Defensive coding means crashing loudly, not silently tolerating bad
    internal state.** In internal CP-SAT code, never add fallback logic to
    tolerate or "polish" malformed inputs (early returns, silent no-ops,
    clamping, or truncating mismatched parallel arrays such as
    `coeffs.size() != vars.size()`): hiding corrupted internal state risks
    reporting a wrong `OPTIMAL` or false `INFEASIBLE`. Fail fast with
    `DCHECK`/`CHECK` (or let bounds checks crash) so invariant violations
    surface in testing and fuzzing. Perform graceful input validation **only**
    at public model entry points for untrusted user models (such as
    `ValidateCpModel()`).
-   **Trust solver preconditions and use `DCHECK`, not runtime fallbacks:**
    -   Variable indices in validated `CpModelProto` (`LinearConstraintProto`,
        `CpObjectiveProto`, etc.) are **always positive**
        (`RefIsPositive(var)`). Negative references exist only for literals.
        Never branch on `RefIsPositive` for variables.
    -   Constraints reaching presolve rules are **canonicalized**: assume
        variables and literals are active representatives and linear
        coefficients are non-zero. Do not re-call `GetLiteralRepresentative()`
        or guard against zero coefficients / `x => x` inside presolve rules;
        `DCHECK` if needed.
    -   Affine representatives of Boolean literals are **always usable as
        literals**. Do not invent fallback resolution helpers for non-literal
        representatives.
    -   Validated MIP models do not contain `NaN`, and `ExactSumLb`/`ExactSumUb`
        already handle infinities—do not add redundant
        `std::isnan`/`std::isfinite` guards.
    -   MIP presolve passes on `MipModelProto` / `MipModelProtoWrapper` follow
        the `(F_in, F_out)` contract in `ortools/sat/mip_model.proto`: variable
        bounds are exact, passes must preserve `F_in` (up to allowed dual
        reductions) and never grow `F_out`, and cutting points in `F_out \ F_in`
        or returning `INFEASIBLE` whenever `F_in` is empty is always sound.
        Local tolerance consumption to avoid infeasibility is a best-effort
        repair, not a guarantee to preserve `F_out`.
-   **Keep functions status-free when they cannot fail.** Do not add
    `FeasibilityStatus` return types speculatively.
-   **Drop no-op guards.** Do not guard operations that are already safe/cheap
    on empty or zero inputs (`if (tol != 0.0)`, `if (!v.empty())` before a loop,
    `if (n > 0)` before `absl::bit_width(n)`).
-   **On presolve timeout, abort simply.** Return `UNKNOWN` / unbounded
    (`Domain(kint64min, kint64max)`) without reading partial bounds from a
    half-presolved proto.
-   **Assertion hygiene:**
    -   Never use `#ifndef NDEBUG` blocks or guards; use `DCHECK(...)` instead.
    -   Do not add redundant `DCHECK`s right after already validating the same
        condition, and omit verbose stream messages on internal
        `CHECK`/`DCHECK`s that should never trigger.
    -   **Do** use `CHECK` across external/CP-SAT API boundaries, when pointer
        non-nullness is non-local, and before dereferencing `std::optional`
        (`CHECK(opt.has_value())`; avoid unprotected `*opt` or `.value()`).

## 3. Arithmetic & Overflow Idioms

-   **Avoid `absl::int128`** when CP-SAT's overflow preconditions guarantee
    `int64_t` suffices. If 128-bit arithmetic is genuinely required in a rare
    site, make it explicit in the function name (e.g.,
    `*Using128bitArithmetic()`).
-   **Prefer `AddIntoOverflow()` and `MulIntoOverflow()`**
    (`ortools/util/saturated_arithmetic.h`) over `CapAdd()`, `CapSub()`, and
    `CapProd()`—they are faster, cleaner, and non-sticky.
-   **Do not use capped arithmetic** (`CapAbs`, `CapAdd`, `CapProd`) on values
    already bounded by model preconditions.
-   In relaxations and evaluators, abort via `AddIntoOverflow()` and skip the
    constraint rather than silently saturating with `CapSub()`.
-   Watch for signed `int64_t` overflow UB when summing domain sizes, and
    `inf - inf` / `0 * inf` edge cases in floating-point helpers.

## 4. Reuse Existing OR-Tools & Abseil Utilities

Search existing helpers before writing new utilities:

-   **Abseil**: `absl::c_sort`, `absl::c_is_sorted`, `absl::Cleanup` (not custom
    RAII structs), `absl::bit_width()` (not `std::log` for `O(n log n)` work
    units), `absl::flat_hash_map`, `absl::StrCat` (not `std::to_string` + `+`).
-   **Time & deterministic time**: `DeterministicTimer` / `DeterministicTimer2`
    (`ortools/util/deterministic_time.h`), `TimeLimitCheckEveryNCalls` and
    `ScopedDeterministicTimeAccounting` (`ortools/util/time_limit.h`). Prefer
    `TimeLimitCheckEveryNCalls` or `%` modulo over `(i & 1023) == 0`.
-   **Overflow & bounds**: `LinearOverflowChecker`
    (`ortools/sat/cp_model_checker.h`), `SafeDoubleToInt64()`
    (`ortools/sat/util.h`), `AtMinOrMaxInt64()`
    (`ortools/util/saturated_arithmetic.h`), `Domain::AdditionWith()` /
    `Domain::InverseMultiplicationBy()`, `AffineExpr::Const()` / `is_constant()`
    (`ortools/sat/cp_model_utils.h`).
-   **Exact floating-point bounds**: `TightSum`, `SumBounds`, `ProdBounds`,
    `QuotientBounds`, `ExactSumLb`/`Ub`, `ExactProdLb`/`Ub`,
    `ExactQuotientLb`/`Ub` (`ortools/util/full_precision_inequalities.h`)
    instead of `FastStepDown`/`FastStepUp` or ad-hoc rounding.
-   **Validation & debugging**: Reuse `ModelIsValid()` /
    `DomainInProtoIsValid()` and `proto.DebugString()` instead of duplicating
    checks or formatters.

## 5. Naming, Vocabulary & Code Style

-   **Name functions for what they do (and their side effects), not for how or
    where they are used.** A reader should understand what a function computes
    or mutates from its name alone, independent of its current call site. Avoid
    vague `Check*` prefixes on boolean functions (prefer `Should*`, `Is*`,
    `ConstraintOnlyUses*`), make mutating side effects obvious
    (`SetTypeAndBoolArgument`, `FinishTask`), and keep names synchronized when
    semantics or scope change.
-   **Avoid obscure abbreviations in function names and arguments**
    (`implications` not `imps`, `var_domain_before_substitution` not `*_sub`).
    Standard CP-SAT abbreviations (`amo`, `lit`, `var`, `ct`) and short local
    variable names (`c`, `v`) inside a function body are fine when they improve
    readability.
-   **Use standard CP-SAT vocabulary:**
    -   `var` (never `ref`) for positive variable indices; `lit` or `literal`
        (never `x` or `ref`) for signed literals.
    -   `new_size` (not `write`) for in-place compaction loops.
    -   `var_to_...` / `var_will_be_...` for vectors indexed by variable index.
    -   `new_ct` in `AddConstraint()` callbacks; `mutable_ct` in
        `ModifyConstraint()` callbacks (never `new_ct` for an existing
        constraint).
-   **Formatting & local flow:**
    -   Put a blank line before doc comments separating functions/members;
        append `()` to function names in comments.
    -   Prefer early returns to reduce indentation, single-line early returns
        where concise, braces on multi-line `if` statements, and separate
        `if (...) continue;` lines over compound conditions.
    -   Do not introduce redundant `{}` scopes, and do not remove existing
        variable-scoping `{}` blocks.
    -   Declare variables near first use unless hoisted outside a loop to reuse
        allocations. Follow Google C++ class declaration order (nested types
        first) and consider `ABSL_REQUIRE_EXPLICIT_INIT` when explicit call-site
        initialization is clearer than defaults.

## 6. Comments & Documentation

-   **Comment *why* in code, not just in the change description:** always
    document non-obvious return semantics (especially `bool` helpers),
    overflow-sensitive expressions, determinism requirements, `-0.0`
    normalization, delayed mutations, magic arguments (`/*lbd=*/-1`), and
    logical stages in long functions.
-   **Keep comments self-contained and grounded in the current state.** Never
    reference planned future classes/refactors, prototype code, or distant
    internal details (e.g., CP-SAT mutexes or internal array offsets). Proto
    comments must be readable standalone at the API entry point and must not
    over-promise guarantees that future dual reductions may relax.
-   **Update existing comments and `TODO`s** when modifying surrounding code.
-   **End sentences in code comments with a period (`.`).** Even single-line
    comments that form a sentence or phrase should end with a trailing period.

## 7. Performance, Complexity & Solver Architecture

-   **Prevent accidental `O(N^2)` complexity—even in `DCHECK`s.** Never copy
    full models or run quadratic scans in `DCHECK`s (they time out debug tests),
    avoid `while (true)` full-variable scans, and never call
    `CanonicalizeConstraint()` inside nested constraint-pair loops.
-   **Prefer dense `std::vector`, `CompactVectorVector`, and sorted scans over
    hash maps** when indexing by variable/constraint IDs (`O(num_variables)`) or
    operating on already-sorted lists. Use `CompactVectorVector`
    (`ortools/sat/util.h`) instead of `std::vector<std::vector<>>` and, in many
    cases, `absl::flat_hash_map<int, std::vector<>>`. Reuse `tmp_*` scratch
    buffers and mutate protos in place in hot loops. Avoid double map lookups
    (`find()` once or check `insert().second`).
-   **Do not micro-optimize cold paths** at the expense of readability (wait for
    `cpu_profile` evidence), and never break class invariants (e.g., multi-call
    `Propagate()` contracts) for local speedups.
-   **Respect architectural boundaries & keep heuristics simple:**
    -   Do not suppress presolve simplifications to work around propagator
        inefficiencies—fix the propagator (or add an explicit `TODO` if a
        temporary workaround is approved).
    -   Avoid magic-threshold presolve rules (e.g., `degree <= 16`), speculative
        narrow rules, hardcoded heuristic cutoffs, and dead stat counters.
    -   Always record new presolve rules with explicit
        `context->UpdateRuleStats()` names, capture the returned index from
        `AddConstraint()` instead of assuming `NumConstraints() - 1`, and
        recanonicalize after fixing variables before running further passes on
        the same constraint.
    -   Do not rename/deprecate `SatParameters` fields casually, and always add
        validation in `parameters_validation.cc` for new parameters.
    -   Keep OR-Tools open-source compatible: use `proto2` when custom defaults
        are needed, give new proto messages unique names, and do not add any
        copyright headers.

## 8. Testing, Benchmarking & Change Hygiene

-   **Test semantics, not weak proxies.** Assert actual mathematical/solver
    properties (e.g., a generated cut strictly separates an infeasible point
    while preserving feasible points, not just `num_cuts >= 1`) and cover
    non-trivial branches so mutation tests pass. Do not add `*ForTesting()`
    hooks to production classes when public observables suffice.
-   **Do not disable test randomization.** Never set
    `permute_variable_randomly`, `permute_presolve_constraint_order`, or
    `use_absl_random` to `false` in `SatParameters` to deflake, stabilize, or
    speed up a test. Although disabling randomization can make a test appear
    less flaky, it masks reliance on a particular optimal solution or lucky
    search path—causing the test to break out of the blue when an unrelated
    valid solver change alters that chain of events. Fix the underlying cause
    instead (e.g., assert general validity/optimality properties or reduce the
    test instance size).
-   **Keep changes small, single-purpose, and diff-clean.** Split refactorings
    from behavioral changes. Before requesting review, audit the full diff for
    stray/leftover edits, braces, and indentation, and ensure the description
    explains every non-obvious change (including any incidental bug fixes).
-   **Benchmarking discipline:** Check soundness (`OPTIMAL`/`FEASIBLE` ↔
    `INFEASIBLE` flips) and crashes first. Never judge a single benchmark run
    1-vs-1—compare across many historical baselines or multiple seeds (3–10) to
    account for variance, look-elsewhere tails, and baseline drift, and confirm
    striking per-instance wins or regressions with multi-seed local reruns on
    the same machine.
