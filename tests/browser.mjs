// The functions in a browser: the extension runs on the browser test host of the SDK, each instance in a Web Worker. The
// host calls only table functions, so lua_browser has lua and lua_json as table functions too (BUILD.bazel).

export default ({ run, assert, assertEqual }) => {
    const call = async (name, args) => (await run({ name, arguments: args })).rows;
    const lua = (...args) => call('lua', args);
    const error = (name, ...args) =>
        call(name, args).then(
            () => 'no error',
            e => e.message,
        );

    describe('lua', () => {
        it('runs a script', async () => {
            assertEqual(await lua('return 1 + 2'), [['3']], 'the result');
            assertEqual(await lua('return _VERSION'), [['Lua 5.5']], 'the version');
            assertEqual(await lua('return "aa" .. context', 'cc'), [['aacc']], 'the context');
            assertEqual(await lua('return ctx', 'abc', 'ctx'), [['abc']], 'the context of another name');
        });

        it('fails with the errors of Lua', async () => {
            const message = await error('lua', 'aaa');
            assert(message.includes('Lua Error: [string "line"]:1: syntax error near <eof>'), message);
            const raised = await error('lua', "error('x')");
            assert(raised.includes('Lua Error: [string "line"]:1: x'), raised);
        });

        it('catches errors with pcall', async () => {
            const result = await lua("local ok, e = pcall(error, 'y', 0) return tostring(ok) .. e");
            assertEqual(result, [['falsey']], 'the result');
        });

        it('has a sandbox', async () => {
            assertEqual(await lua('return type(io) .. type(os) .. type(require)'), [['nilnilnil']], 'the libraries');
        });

        it('yields when the host wants its thread back', async () => {
            const { rows, yields } = await run({
                name: 'lua',
                arguments: ['local n = 0 for i = 1, 1000000 do n = n + i end return n'],
                yieldWhenRunning: 1,
            });
            assertEqual(rows, [['500000500000']], 'the result');
            assert(yields > 10, `${yields} yields`);
        });
    });

    describe('lua_json', () => {
        it('decodes and encodes JSON', async () => {
            const string = await call('lua_json', ['return context["hello"]', '{"hello":"world"}']);
            assertEqual(string, [['"world"']], 'a string');
            assertEqual(await call('lua_json', ['return {context[1], 123}', '["a"]']), [['["a",123]']], 'an array');
        });

        it('fails on what JSON does not have', async () => {
            const message = await error('lua_json', 'return print', 'null');
            assert(message.includes("type 'function' is not supported by JSON."), message);
        });
    });
};
