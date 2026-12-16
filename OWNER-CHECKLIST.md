# Owner checklist: DuckDB community extensions

State: the extension builds in CI for DuckDB v2.0.1 and v2.0.0 (Linux amd64/arm64, macOS arm64/amd64, Windows
amd64); every tag `v<version>` makes a GitHub release with the binaries. It is **not** submitted to the
[DuckDB community extensions](https://github.com/duckdb/community-extensions) repository. Submitting is yours.

1. **Check the name.** `exponentialcms` must still be free: <https://duckdb.org/community_extensions/list_of_extensions>
   and `extensions/` of duckdb/community-extensions.
2. **Fork and branch** duckdb/community-extensions under the se7enxweb account.
3. **Add** `extensions/exponentialcms/description.yml`: copy
   [community-extension/description.yml](community-extension/description.yml); `repo.ref` is the commit of the tag
   that is submitted (`git rev-list -n 1 v0.0.1`), already filled in on `main`.
4. **Open the pull request** with the text below. Their CI builds and tests every platform; the tests that need the
   mock API skip there (no `EXP_MOCK_URL`), the others run.
5. **After the merge**: `INSTALL exponentialcms FROM community;` works; add that line to the README and the release
   notes of the next version. Each new release needs a pull request that moves `repo.ref` and `version`.
6. **New DuckDB versions**: community extensions are rebuilt by DuckDB for each release; the GitHub releases here
   carry v2.0.1 and v2.0.0 only. A new DuckDB minor may change the C++ extension API: CI here shows it first when
   `duckdb_version` in `.github/workflows/ci.yml` is raised.

## Pull request text

Title: `Add exponentialcms: the content API of Exponential CMS sites as table functions`

> This adds `exponentialcms`, an extension that reads the content REST API (`/api/content/v1`) of an Exponential CMS
> site: `exp_children`, `exp_search`, `exp_content`, `exp_resolve` and `exp_classes`.
>
> - HTTP through DuckDB's HTTP client (`HTTPUtil`, httpfs for TLS), no own network stack and no vcpkg dependencies;
>   yyjson (MIT) is vendored for the JSON answers.
> - A secret type `exponential` (TOKEN or API_KEY, scoped by URL) for signed-in requests; tokens are redacted.
> - Projection pushdown, complex filter pushdown (class, language, parent location, lower bound on `modified`)
>   without removing any filter from the plan, and cursor paging page by page.
> - Tests: sqllogictest; the tests against the mock API need `EXP_MOCK_URL` and skip without it.
> - License: MIT OR LGPL-2.1-or-later OR GPL-2.0-or-later.
> - Excluded platforms: wasm (no HTTP client there) and windows_amd64_mingw.
>
> Repository: https://github.com/se7enxweb/exponentialcms-duckdb
