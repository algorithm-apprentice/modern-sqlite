CREATE TABLE dst(id INTEGER PRIMARY KEY, a INT, b INT, c TEXT);
CREATE TABLE src(sid INT, da INT, db INT, nc TEXT);
INSERT INTO dst VALUES (1, 10, 20, 'x'), (2, 30, 40, 'y');
INSERT INTO src VALUES (1, 5, 100, 'x1'), (2, -5, 200, 'y2');
UPDATE dst AS d SET (a, b, c) = (d.a + s.da, s.db, s.nc) FROM src AS s WHERE d.id = s.sid RETURNING d.id, d.a, d.b, d.c;
CREATE TABLE wr(k1 TEXT, k2 INT, v INT, PRIMARY KEY(k1, k2)) WITHOUT ROWID;
INSERT INTO wr VALUES ('a', 1, 10) ON CONFLICT(k1, k2) DO UPDATE SET v = wr.v + excluded.v RETURNING k1, k2, v;
