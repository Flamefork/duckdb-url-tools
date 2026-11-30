// Loads a wasm_eh build of url_tools into DuckDB-Wasm under Node and runs two checks, which prove
// what building the module cannot: that it links, that DuckDB-Wasm finds its entrypoint, that the
// engine accepts its footer, and that a C++ exception thrown and caught inside the module ends
// cleanly. The second check takes that path: the PREPARE's placeholder axis fails the bind with an
// error the duckdb::cxx wrapper throws and catches, and the engine defers the bind to EXECUTE. Its
// axis is 'first', not the default 'last', so the result shows the placeholder reached the bind.
//
// Usage: node load_test.cjs <path to url_tools.duckdb_extension.wasm>
//
// The engine is the package's base bundle, which is DuckDB-Wasm's wasm_eh build. DuckDB-Wasm
// installs an extension only from a repository URL, so the script serves the file itself under the
// path the engine asks for: <repository>/<engine version>/wasm_eh/url_tools.duckdb_extension.wasm.
// The async API is required: LOAD instantiates the module asynchronously.
const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
const path = require("node:path");
const Worker = require("web-worker");
const duckdb = require("@duckdb/duckdb-wasm/dist/duckdb-node.cjs");

const EXTENSION_FILE = "/wasm_eh/url_tools.duckdb_extension.wasm";
// A worker that fails to start leaves the engine's requests unanswered and the script waiting forever,
// so the run fails after this long instead. Unreferenced: a finished run exits without waiting for it.
const TIMEOUT_MS = 120_000;

async function main(extensionPath) {
  const extension = fs.readFileSync(extensionPath);
  const server = http.createServer((request, response) => {
    console.error(`[load_test] GET ${request.url}`);
    if (!request.url.endsWith(EXTENSION_FILE)) {
      response.writeHead(404);
      response.end();
      return;
    }
    response.writeHead(200, { "Content-Type": "application/wasm" });
    response.end(extension);
  });
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));

  const dist = path.dirname(require.resolve("@duckdb/duckdb-wasm/dist/duckdb-node.cjs"));
  const worker = new Worker(path.join(dist, "duckdb-node-base.worker.cjs"));
  const db = new duckdb.AsyncDuckDB(new duckdb.VoidLogger(), worker);
  await db.instantiate(path.join(dist, "duckdb-base.wasm"));
  await db.open({ allowUnsignedExtensions: true });
  const connection = await db.connect();

  const version = (await connection.query("SELECT version() AS v")).toArray()[0].v;
  console.error(`[load_test] engine ${version}`);
  await connection.query(`SET custom_extension_repository = 'http://127.0.0.1:${server.address().port}'`);
  await connection.query("INSTALL url_tools");
  await connection.query("LOAD url_tools");
  const expectValue = async (sql, expected) => {
    assert.equal((await connection.query(sql)).toArray()[0].v, expected, sql);
    console.error(`[load_test] ok: ${sql}`);
  };
  await expectValue("SELECT url_host('https://a.b/c') AS v", "a.b");
  await connection.query("PREPARE q AS SELECT query_param('https://x/?a=1&a=2', 'a', query_values := $1) AS v");
  await expectValue("EXECUTE q('first')", "1");

  await connection.close();
  await db.terminate(); // terminates the worker too
  server.close();
  console.log(`PASS: url_tools loaded into DuckDB-Wasm ${version} (wasm_eh), both checks passed`);
}

if (process.argv.length !== 3) {
  console.error("usage: node load_test.cjs <path to url_tools.duckdb_extension.wasm>");
  process.exit(2);
}
setTimeout(() => {
  console.error(`FAIL: no result after ${TIMEOUT_MS / 1000} s`);
  process.exit(1);
}, TIMEOUT_MS).unref();
main(process.argv[2]).catch((error) => {
  console.error(`FAIL: ${error.stack ?? error}`);
  process.exit(1);
});
