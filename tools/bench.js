// 高效压测：复用 keep-alive 连接，测服务端真实吞吐
// 用法: node bench.js <url> <concurrency> <total>
const http = require('http');
const url = process.argv[2] || 'http://127.0.0.1:38085/api/hello';
const concurrency = parseInt(process.argv[3] || '20', 10);
const total = parseInt(process.argv[4] || '1000', 10);
const u = new URL(url);

const perWorker = Math.ceil(total / concurrency);
let done = 0, failed = 0;
const start = process.hrtime.bigint();

function worker(cb) {
    const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
    let n = 0;
    const next = () => {
        if (n++ >= perWorker) { agent.destroy(); return cb(); }
        const req = http.request({
            hostname: u.hostname, port: u.port, path: u.pathname + u.search,
            method: 'GET', agent, headers: { 'Connection': 'keep-alive' }
        }, (res) => {
            res.resume();
            res.on('end', () => { done++; next(); });
        });
        req.on('error', () => { failed++; done++; next(); });
        req.end();
    };
    next();
}

const workers = [];
for (let i = 0; i < concurrency; i++) workers.push(new Promise(r => worker(r)));
Promise.all(workers).then(() => {
    const ms = Number(process.hrtime.bigint() - start) / 1e6;
    console.log(`并发 ${concurrency}, 请求 ${done}, 耗时 ${Math.round(ms)}ms, ${Math.round(done / (ms / 1000))} req/s${failed ? ', 失败 ' + failed : ''}`);
});
