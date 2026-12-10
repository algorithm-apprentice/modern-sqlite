CREATE TEMP TABLE tt(k INT PRIMARY KEY, v TEXT);
EXPLAIN SELECT ceil(-2.3), floor(2.3), trunc(-2.9), pow(2, 8), mod(17, 5), sqrt(81), concat_ws('-', 'a', NULL, 'b'), hex(unhex('48656C6C6F'));
EXPLAIN QUERY PLAN SELECT id FROM fuzz_target WHERE value = 'one';
SELECT schema, name, type FROM pragma_table_list ORDER BY schema, name;
SELECT cid, name, type FROM pragma_table_info('fuzz_target') ORDER BY cid;
SELECT seqno, cid, name FROM pragma_index_info('fuzz_target_value_score') ORDER BY seqno;
