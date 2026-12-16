-- backend: sqlite
-- CREATE TRIGGER .. END is one statement, also with CASE .. END and an identifier ending in "end"
create table t(a, legend);
create table log(x);
CREATE TEMP TRIGGER tr AFTER INSERT ON t BEGIN
  insert into log values (case when new.a > 1 then 'big' else 'small' end);
  update t set legend = new.a * 10 where a = new.a;
END;
insert into t(a) values (1), (5);
select * from log;
select a, legend from t;
