# Changelog

## 0.0.1

- Added: The DuckDB extension `exponentialcms` for the content REST API `/api/content/v1` of an Exponential site
  (core contract): the table functions `exp_children`, `exp_search`, `exp_content`, `exp_resolve` and `exp_classes`.
- Added: Content rows with typed columns (ids, class, names, languages, timestamps, location) and the fields as a JSON
  column; `flatten := true` adds one typed column per field, from the class definition when signed in or inferred
  from the first item otherwise.
- Added: Projection pushdown, filter pushdown of class, language, parent location (search) and a lower bound on
  `modified` (children read by `MODIFIED DESC` stop early), and paging by `nextCursor` page by page.
- Added: The secret type `exponential` (`TOKEN` or `API_KEY`, scoped by URL) for signed-in requests; HTTP through
  DuckDB's HTTP client and httpfs.
- Added: sqllogictest tests against a mock API, CI that builds for DuckDB v2.0.1 and v2.0.0 on Linux, macOS and
  Windows, runs the examples against the demo site and releases the binaries of each tag.
