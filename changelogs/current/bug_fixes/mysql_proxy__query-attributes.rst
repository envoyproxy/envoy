Fixed the MySQL proxy filter to parse the queries of clients that support `query attributes
<https://dev.mysql.com/doc/refman/8.0/en/query-attributes.html>`_, such as the clients of MySQL 8.0.
Previously, all of their queries were counted as parse errors and no dynamic metadata was emitted for
them. The filter now also parses the queries of prepared statements.
