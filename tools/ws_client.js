// WebSocket 客户端测试脚本
// 用法: node ws_client.js <url> [要发送的消息...]
const url = process.argv[2] || 'ws://127.0.0.1:38083/ws';
const msgs = process.argv.slice(3);

const ws = new WebSocket(url);

let received = [];
let done = false;

const timer = setTimeout(() => {
    console.log('TIMEOUT');
    console.log('received:', JSON.stringify(received));
    process.exit(1);
}, 8000);

ws.onopen = () => {
    console.log('OPEN');
    if (msgs.length === 0) {
        setTimeout(() => { ws.close(); }, 500);
    } else {
        // 依次发送
        let i = 0;
        const sendNext = () => {
            if (i >= msgs.length) {
                setTimeout(() => { ws.close(); }, 300);
                return;
            }
            ws.send(msgs[i++]);
            setTimeout(sendNext, 150);
        };
        setTimeout(sendNext, 150);
    }
};

ws.onmessage = (ev) => {
    const data = typeof ev.data === 'string' ? ev.data : Buffer.from(ev.data).toString('hex');
    received.push(data);
    console.log('MESSAGE:', data);
};

ws.onerror = (e) => {
    console.log('ERROR:', e.message || e);
};

ws.onclose = (ev) => {
    console.log('CLOSE: code=' + ev.code + ' reason=' + ev.reason);
    clearTimeout(timer);
    console.log('TOTAL RECEIVED:', received.length);
    process.exit(0);
};
