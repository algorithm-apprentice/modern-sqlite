SELECT json('{a: 1, b: ''hi'', c: +2, d: .5, e: 5., f: 0x10, g: [1,2,], /*c*/ h: true}');
SELECT json(jsonb('{"a":1,"b":[2,3,{"c":"hi"}],"d":null,"e":true,"f":false}'));
SELECT json_valid(jsonb('{"k":1}'), 4), json_valid(jsonb('{"k":1}'), 8), json_valid(X'deadbeef', 12);
SELECT json(jsonb_set(jsonb('[1,2,3]'), '$[#]', 4, '$[#-2]', 99));
SELECT json(jsonb_patch(jsonb('{"a":1,"b":2}'), jsonb('{"b":null,"c":3}')));
SELECT key, value, type FROM json_each(jsonb('{"a":1,"b":[2,3]}')) ORDER BY key;
SELECT fullkey, value, type FROM json_tree(jsonb('{"a":1,"b":[2,3]}')) ORDER BY id;
