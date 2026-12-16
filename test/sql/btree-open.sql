-- backend: btree
-- the B-tree files: NAME.db (the log of the rows) and NAME.idx (the trees) keep the tables across .open
.backend btree
.open sqltest-bt.db
create table k(id integer primary key, v text);
create index kv on k(v);
insert into k(v) values ('kept'), ('also'), ('third');
delete from k where v = 'also';
.open :memory:
select count(*) from k;
.open sqltest-bt.db
select id, v from k order by v;
select id from k where v = 'third';
insert into k(v) values ('fourth');
select max(id) from k;
drop table k;
.open sqltest-bt.db
select * from k;
.backend nosuch
