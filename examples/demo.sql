-- Example queries against the public demo site (read-only, anonymous).
-- duckdb < examples/demo.sql   (the extension and httpfs loaded)
.mode markdown
.echo on

-- The pages right below the root of the site
SELECT location_id, class_identifier, name, modified
FROM exp_children('https://demo.exponential.earth', 2)
ORDER BY priority;

-- Articles anywhere below the "Fit & Healthy" front page, newest first; class is pushed into the request
SELECT id, name, url_alias
FROM exp_children('https://demo.exponential.earth', 97, depth := 3)
WHERE class_identifier = 'ng_article'
ORDER BY modified DESC
LIMIT 5;

-- Content changed since a date: the scan reads by MODIFIED DESC and stops at the bound
SELECT count(*) AS changed_since_2022_12
FROM exp_children('https://demo.exponential.earth', 97, depth := 3)
WHERE modified >= TIMESTAMPTZ '2022-12-01 00:00:00+00';

-- Search, grouped by class
SELECT class_identifier, count(*) AS hits
FROM exp_search('https://demo.exponential.earth', 'healthy')
GROUP BY ALL
ORDER BY hits DESC, class_identifier;

-- One content by id, its fields flattened into typed columns (inferred, no sign-in needed)
SELECT id, name, title, typeof(title) AS title_type
FROM exp_content('https://demo.exponential.earth', 95, flatten := true);

-- A URL alias resolved
SELECT id, location_id, class_identifier, name, url
FROM exp_resolve('https://demo.exponential.earth', '/');

-- Articles with typed field columns (inferred from the first item without a sign-in)
SELECT name, typeof(body) AS body_type, len(authors::VARCHAR) > 2 AS has_authors
FROM exp_children('https://demo.exponential.earth', 97, depth := 3, class := 'ng_article', flatten := true)
LIMIT 3;
