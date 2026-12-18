// The functions in a browser: the extension runs on the browser test host of the SDK, each instance in a Web Worker,
// which runs the scalar functions on rows of arguments, and lua_table. The host has no table inputs for lua_each.

export default ({ run, scalar, assert, assertEqual }) => {
    // The results of a function on rows of arguments
    const call = async (name, rows, constants) => (await scalar({ name, rows, constants })).results;
    // The result of lua for one row
    const lua = async (...args) => (await call('lua', [args]))[0];
    const error = (name, ...args) =>
        call(name, [args]).then(
            () => 'no error',
            e => e.message,
        );

    describe('lua', () => {
        it('runs a script', async () => {
            assertEqual(await lua('return 1 + 2'), '3', 'the result');
            assertEqual(await lua('return _VERSION'), 'Lua 5.5', 'the version');
            assertEqual(await lua('return "aa" .. context', 'cc'), 'aacc', 'the context');
            assertEqual(await lua('return ctx', 'abc', 'ctx'), 'abc', 'the context of another name');
            assertEqual(await lua('return context == nil', null), 'true', 'a NULL context');
        });

        it('runs the script of every row with its context', async () => {
            const rows = [
                ['return "Hello " .. context', 'World', null],
                ['return context + 1', '41', null],
                [null, 'x', null],
                ['return n:upper()', 'ada', 'n'],
            ];
            assertEqual(await call('lua', rows), ['Hello World', '42', null, 'ADA'], 'the results');
        });

        it('runs the scripts of the rows with a constant context', async () => {
            const rows = [['return context'], ['return ctx:upper()'], [null]];
            const results = await call('lua', rows, ['abc', 'ctx']);
            assertEqual(results, ['nil', 'ABC', null], 'the results');
        });

        it('fails with the errors of Lua', async () => {
            const message = await error('lua', 'aaa');
            assert(message.includes('Lua Error: [string "line"]:1: syntax error near <eof>'), message);
            const raised = await error('lua', "error('x')");
            assert(raised.includes('Lua Error: [string "line"]:1: x'), raised);
        });

        it('catches errors with pcall', async () => {
            const result = await lua("local ok, e = pcall(error, 'y', 0) return tostring(ok) .. e");
            assertEqual(result, 'falsey', 'the result');
        });

        it('has a sandbox', async () => {
            assertEqual(await lua('return type(io) .. type(os) .. type(require)'), 'nilnilnil', 'the libraries');
        });

        it('yields when the host wants its thread back', async () => {
            const { results, yields } = await scalar({
                name: 'lua',
                rows: [['local n = 0 for i = 1, 1000000 do n = n + i end return n']],
                yieldWhenRunning: 1,
            });
            assertEqual(results, ['500000500000'], 'the result');
            assert(yields > 10, `${yields} yields`);
        });

        it('takes the context only as text', async () => {
            const message = await error('lua', 'return context', 5);
            assert(message.includes('argument 2 of lua, context, is Int64 and not Utf8'), message);
        });
    });

    describe('lua_json', () => {
        it('decodes and encodes JSON', async () => {
            const string = await call('lua_json', [['return context["hello"]', '{"hello":"world"}']]);
            assertEqual(string, ['"world"'], 'a string');
            const arrays = await call('lua_json', [
                ['return {context[1], 123}', '["a"]'],
                ['return context[1] + context[2]', '[1, 2]'],
            ]);
            assertEqual(arrays, ['["a",123]', '3'], 'arrays');
        });

        it('fails on what JSON does not have', async () => {
            const message = await error('lua_json', 'return print', 'null');
            assert(message.includes("type 'function' is not supported by JSON."), message);
        });
    });

    describe('lua_table', () => {
        it('returns the rows that a script emits', async () => {
            const script = 'for i = 1, tonumber(context) do emit { n = i, s = "row " .. i } end';
            const { rows } = await run({ name: 'lua_table', arguments: [script, 'n bigint, s varchar', '2'] });
            assertEqual(rows, [['1', 'row 1'], ['2', 'row 2']], 'the rows');
        });

        it('runs the parts on several instances', async () => {
            const script = 'for i = part, 10000, parts do for j = 1, 100 do end emit { n = i } end';
            const { rows, yields } = await run({
                name: 'lua_table',
                arguments: [script, 'n bigint', null, null, 8],
                yieldWhenRunning: 1,
            });
            const numbers = rows.map(([n]) => Number(n)).sort((a, b) => a - b);
            assertEqual(numbers.length, 10000, 'the number of rows');
            assert(
                numbers.every((n, i) => n === i + 1),
                'every number once',
            );
            assert(yields > 0, `${yields} yields`);
        });

        it('fails with the errors of emit', async () => {
            const message = await run({ name: 'lua_table', arguments: ['emit { x = 1 }', 'n bigint'] }).then(
                () => 'no error',
                e => e.message,
            );
            assert(message.includes('emit: there is no column x'), message);
        });
    });
};
