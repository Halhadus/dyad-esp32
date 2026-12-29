"use strict";
const $ = id => document.getElementById(id);
const decoder = new TextDecoder();
let port, reader, writer, reading, pending, buffer = new Uint8Array(), queue = Promise.resolve(), refreshing = false, settingsLoaded = false;
function message(error) { $("error").textContent = error ? String(error.message || error) : ""; $("error").hidden = !error; }
function crc(bytes) {
    let value = 0;
    for (const byte of bytes) {
        value ^= byte << 8;
        for (let bit = 0; bit < 8; bit++) value = (value & 32768 ? value << 1 ^ 0x1021 : value << 1) & 65535;
    }
    return value;
}
function words(...values) { const bytes = new Uint8Array(values.length * 4), view = new DataView(bytes.buffer); values.forEach((v,i) => view.setUint32(i*4,v,true)); return bytes; }
function readInt(data, off = 0) { return new DataView(data.buffer,data.byteOffset,data.byteLength).getInt32(off,true); }
function decodeName(data) { return decoder.decode(data.subarray(0, data.indexOf(0) < 0 ? data.length : data.indexOf(0))); }
function append(a,b) { const data = new Uint8Array(a.length+b.length); data.set(a); data.set(b,a.length); return data; }
function consume() {
    let offset = 0;
    while (offset < buffer.length) {
        const start = buffer.indexOf(0xa5, offset);
        if (start < 0) { offset = buffer.length; break; }
        offset = start;
        if (start + 1 === buffer.length) break;
        if (buffer[start + 1] !== 0x5a) { offset++; continue; }
        if (start + 6 > buffer.length) break;
        const len = buffer[start + 4] | buffer[start + 5] << 8;
        if (len > 1272) { offset++; continue; }
        const end = start + len + 8;
        if (end > buffer.length) break;
        const packet = buffer.subarray(start, end);
        if (crc(packet.subarray(0, len + 6)) !== (packet[len + 6] | packet[len + 7] << 8)) {
            offset++;
            continue;
        }
        offset = end;
        if (!pending || packet[2] !== pending.command || !(packet[3] & 128)) continue;
        const item = pending; pending = null; clearTimeout(item.timer);
        const data = packet.subarray(6, len + 6);
        if (packet[3] & 64) item.reject(new Error("Board rejected command 0x" + packet[2].toString(16) + " (" + (data.length === 4 ? readInt(data) : "protocol error") + ")"));
        else item.resolve(data);
    }
    if (offset) buffer = buffer.slice(offset);
}
async function readLoop() {
    try {
        while (true) {
            const {value, done} = await reader.read();
            if (done) break;
            buffer = append(buffer,value); consume();
            if (buffer.length > 8192) buffer = buffer.slice(-1);
        }
    } catch(error) { message(error); }
    finally {
        if (pending) { clearTimeout(pending.timer); pending.reject(new Error("Serial connection closed")); pending=null; }
        reader.releaseLock(); reader=null;
        $("connection").textContent="Disconnected";
    }
}
function command(command, payload = new Uint8Array()) {
    const run = async () => {
        if (!writer || !reader) throw new Error("Connect a board first.");
        if (payload.length > 1272) throw new Error("Command too large");
        const packet = new Uint8Array(payload.length+8);
        packet.set([0xa5,0x5a,command,0,payload.length&255,payload.length>>8]); packet.set(payload,6);
        const sum = crc(packet.subarray(0,packet.length-2)); packet[packet.length-2]=sum&255; packet[packet.length-1]=sum>>8;
        let item;
        const response = new Promise((resolve,reject) => {
            item = {command,resolve,reject,timer:setTimeout(() => {
                if (pending===item) pending=null;
                reject(new Error("Serial response timed out. Check the connection and firmware."));
            },5000)}; pending=item;
        });
        try { await writer.write(packet); } catch(error) { clearTimeout(item.timer); pending=null; item.reject(error); }
        return response;
    };
    const result=queue.then(run); queue=result.catch(()=>{}); return result;
}
async function disconnect() {
    if (reader) await reader.cancel();
    if (reading) await reading;
    await queue;
    if (writer) { writer.releaseLock(); writer=null; }
    if (port) { await port.close(); port=null; }
    settingsLoaded=false; buffer=new Uint8Array(); $("connect").textContent="Connect board";
}
async function connect() {
    if (port) return disconnect();
    if (!navigator.serial) throw new Error("Web Serial requires desktop Chrome or Edge. Open this dashboard through the localhost server.");
    port=await navigator.serial.requestPort();
    try {
        await port.open({baudRate:115200});
        reader=port.readable.getReader(); writer=port.writable.getWriter(); reading=readLoop();
        $("connect").textContent="Disconnect";
        $("connection").textContent="Connected";
        await refresh();
    } catch(error) { await disconnect(); throw error; }
}
function renderPower(data) {
    if (data.length < 64 || (data.length - 32) % 32 !== 0 || ![1, 2].includes(readInt(data)))
        throw new Error("Firmware does not expose a supported PM ABI.");
    const view=new DataView(data.buffer,data.byteOffset,data.byteLength), get=i=>view.getUint32(i*4,true);
    $("frequency").textContent=get(1)+" MHz";
    $("pm-summary").textContent="CPU range "+get(2)+"–"+get(3)+" MHz · idle cores "+[0,1].filter(i=>get(5)&1<<i).join(", ")+" · "+(get(7)?"CPU wait enabled":"Active polling");
    if (!settingsLoaded) { $("governor").value=String(get(4)); $("delay").value=get(6); settingsLoaded=true; }
    const body=$("units"); body.replaceChildren();
    const count=(data.length-32)/32;
    for (let i=0;i<count;i++) {
        const off=32+i*32, row=document.createElement("tr"), select=document.createElement("select");
        const unitName=decodeName(data.subarray(off,off+12));
        const fields=[unitName,view.getUint32(off+16,true)?"On":"Suspended",view.getUint32(off+12,true),view.getUint32(off+24,true),view.getUint32(off+28,true)];
        for(const value of fields) { const cell=document.createElement("td"); cell.textContent=value; row.append(cell); }
        row.children[1].className=fields[1]==="On"?"enabled":"suspended";
        select.setAttribute("aria-label",unitName+" policy");
        for(const [value,text] of [["0","Auto"],["1","Keep on"]]) { const option=new Option(text,value); select.append(option); }
        select.value=String(view.getUint32(off+20,true));
        select.onchange=() => action(async()=>{await command(11,new Uint8Array([i,Number(select.value)])); await refresh();});
        const cell=document.createElement("td");cell.append(select);row.append(cell);body.append(row);
    }
}
async function refresh() {
    if (!port || refreshing) return;
    refreshing=true;
    try {
        const info=await command(2), memory=await command(4);
        if(info.length!==80 || memory.length<16) throw new Error("Unexpected board response");
        $("firmware").textContent=decodeName(info.subarray(16,32));
        $("topology").textContent=info[64]+" / "+info[65];
        $("memory").textContent=(readInt(memory,4)/1024).toFixed(1)+" KiB";
        renderPower(await command(10));
        const text=decoder.decode(await command(5)); if(text) { $("logs").textContent=($("logs").textContent+text).slice(-40000); $("logs").scrollTop=$("logs").scrollHeight; }
    } finally { refreshing=false; }
}
async function action(fn) { try { message(null); await fn(); } catch(error) { message(error); } }
$("connect").onclick=()=>action(connect);
$("clear-log").onclick=()=>{$("logs").textContent="";};
$("power-form").onsubmit=event=>{event.preventDefault();action(async()=>{
    await command(12,words(Number($("delay").value)));
    await command(7,words(1,Number($("governor").value)));
    settingsLoaded=false; await refresh();
});};
$("exec-form").onsubmit=event=>{event.preventDefault();action(async()=>{
    const data=await command(Number($("exec-mode").value),new TextEncoder().encode($("exec-path").value));
    const pid=readInt(data); $("pid").value=pid; $("application-result").textContent="Started process "+pid;
});};
$("wait-form").onsubmit=event=>{event.preventDefault();action(async()=>{
    const data=await command(33,words(Number($("pid").value)));
    if(data.length!==8) throw new Error("Invalid process status");
    $("application-result").textContent=readInt(data)?"Process "+readInt(data)+" exited with status "+readInt(data,4):"Process is running";
});};
$("usb-form").onsubmit=event=>{event.preventDefault();action(async()=>{await command(9,new Uint8Array([Number($("usb-mode").value)]));await refresh();});};
$("upload-form").onsubmit=event=>{event.preventDefault();action(async()=>{
    const file=$("file").files[0], path=$("upload-path").value, encoded=new TextEncoder().encode(path);
    if(!file || !encoded.length || encoded.length>95 || path.includes("\0")) throw new Error("Choose an ELF and a valid board path.");
    const data=new Uint8Array(await file.arrayBuffer());
    if(data.length<52 || data[0]!==127 || decoder.decode(data.slice(1,4))!=="ELF") throw new Error("Selected file is not an ELF.");
    const opened=await command(16,append(words(0x601),encoded)), fd=readInt(opened);
    try {
        for(let offset=0;offset<data.length;offset+=512) {
            const chunk=data.slice(offset,offset+512), result=await command(18,append(words(fd),chunk));
            if(readInt(result)!==chunk.length) throw new Error("Short filesystem write");
            $("application-result").textContent="Uploading "+Math.min(offset+512,data.length)+" / "+data.length+" bytes";
        }
    } catch (error) {
        try { await command(19, words(fd)); } catch {}
        throw error;
    }
    await command(19, words(fd));
    $("exec-path").value=path; $("application-result").textContent="Uploaded "+data.length+" bytes to "+path;
});};
setInterval(()=>{if(reader && writer && !refreshing) action(refresh);},1500);
if(!navigator.serial) message(new Error("Use desktop Chrome or Edge with Web Serial. Start tools/dashboard.py and open its localhost address."));
