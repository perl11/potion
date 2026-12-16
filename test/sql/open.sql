-- backend: sqlite
-- .open switches the database: a file one keeps the table across the reopen
.open sqltest-open.db
create table k(v);
insert into k values ('kept');
.open :memory:
select count(*) from sqlite_master;
.open sqltest-open.db
select v from k;
drop table k;
