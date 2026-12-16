-- backend: sqlite
-- tables, NULL, quotes, floats and blobs, as the sqlite3 shell prints them
create table t(a, b);
insert into t values (1, 'x'), (2, NULL), (3.5, 'y''z');
select * from t;
select a + 1, b from t where a > 1 order by a;
select 1e300*10, -0.0, x'41', 2.5, 100.0, 1e20;
;;
select 'a;b', "a", [b], `c` from (select 1 as a, 2 as b, 3 as c); /* a ; in a comment */ select 'next';
select
  count(*)  -- the rows
from t;
