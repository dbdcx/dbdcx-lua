// The functions in Hyper: SQL on the hyperdb-wasm of the SDK, which installs the extension like an application does.

export default ({ sql, assertEqual }) => {
    describe('lua in Hyper', () => {
        it('runs a script for each row', async () => {
            const { rows } = await sql(`
                SELECT lua('return "Hello " .. n:upper()', name, 'n')
                FROM (VALUES ('Ada'), ('Grace')) AS t(name)
                ORDER BY name`);
            assertEqual(rows, [['Hello ADA'], ['Hello GRACE']], 'the results');
        });

        it('takes and returns JSON', async () => {
            const { rows } = await sql(`
                SELECT (lua_json('return { sum = context[1] + context[2] }', '[1, 2]') ->> 'sum')`);
            assertEqual(rows, [['3']], 'a field of the result');
        });

        it('returns the rows of parallel parts', async () => {
            const { rows } = await sql(`
                SELECT count(*), sum(n)
                FROM lua_table('for i = part, 100000, parts do emit { n = i } end', 'n bigint', NULL, NULL, 8)`);
            assertEqual(rows, [['100000', '5000050000']], 'every number once');
        });

        it('reads a table', async () => {
            const { rows } = await sql(`
                SELECT * FROM lua_each(
                    'for word in context.text:gmatch("%a+") do emit { id = context.id, word = word } end',
                    'id bigint, word varchar',
                    TABLE(SELECT * FROM (VALUES (1, 'a rose is'), (2, 'a rose')) AS t(id, text)))
                ORDER BY id, word`);
            const words = [['1', 'a'], ['1', 'is'], ['1', 'rose'], ['2', 'a'], ['2', 'rose']];
            assertEqual(rows, words, 'the words');
        });
    });
};
