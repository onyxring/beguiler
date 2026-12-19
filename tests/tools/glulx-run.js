#!/usr/bin/env node
// Run a Glulx story headless under Quixe and print its text transcript: the Glulx counterpart of
// the `zvm` command the execution tier uses for Z-code.
//
//   node glulx-run.js story.ulx  < input
//
// Each line of stdin answers one line or character input request (a character request takes the
// line's first character, or Return for an empty line). When stdin runs out and the story asks for
// more, the run ends. A fatal VM error is printed as "Glulx fatal error: …" so a test fails on it.
//
// A save or restore's file prompt takes the next line as the file name.
//
// A line `@link N [partial]` clicks the Nth hyperlink printed so far (1-based) instead. `partial` is
// text the player has typed at a pending line prompt without pressing Return; the story sees it if it
// cancels the line input. A click with no hyperlink request pending prints a note and ends the run,
// and a line request that resumes with pre-entered text prints it as `[initial: …]`.
//
// A story that includes <extensions/stdlib/webPage> runs with the page's half of it (beguilex
// media/bgl-webpage.js, or $BGL_WEBPAGE_JS). A line `@page TEXT` sends TEXT to the story as a message
// from its page, and each message the story sends its page prints as `[page: kind target] body`.
//
// Quixe comes from $QUIXE_DIR, else beguilex's node_modules (the same install that provides zvm).
'use strict';
const fs = require('fs');
const path = require('path');

const story = process.argv[2];
if(!story || !fs.existsSync(story)){
    console.error(`Usage: glulx-run.js <story.ulx> — "${story || ''}" does not exist`);
    process.exit(2);
}
const quixeDir = process.env.QUIXE_DIR
    || path.resolve(__dirname, '../../../beguilex/node_modules/quixe');

let inputLines = fs.readFileSync(0, 'utf8').split('\n');
if(inputLines.length && inputLines[inputLines.length - 1] === '') inputLines.pop();

// app.js writes each paragraph to the console and Quixe logs its own progress; only the transcript
// below belongs on stdout.
const realLog = console.log;
console.log = () => {};

const Q = require(path.join(quixeDir, 'app.js'));
const out = [];
let finished = false;
function finish(){
    if(finished) return;
    finished = true;
    for(const c of heldContent) collect(c);   // the story never asked for input: nothing to tell apart
    // Exit once the write has drained: a pipe takes 64 KiB at a time, and exiting earlier cuts it off.
    process.stdout.write(out.join('').replace(/^\n+/, '') + '\n', () => process.exit(0));
}

// With GLULX_RUN_GRIDS=1, text-grid windows (status bars, menus) are tracked too, and a snapshot of
// each is printed whenever the story waits for input.
const showGrids = process.env.GLULX_RUN_GRIDS === '1';
// With GLULX_RUN_WINDOWS=1, text printed to a buffer window other than the main one (the one the
// player types into) starts its own line, tagged `[win N] `, so it can't run into the main text.
const tagWindows = process.env.GLULX_RUN_WINDOWS === '1';
let mainWin = null;
const heldContent = [];   // updates that arrived before the main window was known
const grids = new Map();   // window id → array of line strings
// A GlkOte content array mixes { style, text, hyperlink? } objects with bare `style, text` string
// pairs, so a pair's position cannot be read from the array index.
function eachRun(content, fn){
    for(let i = 0; i < content.length; ){
        const item = content[i];
        if(typeof item === 'object' && item){ fn(item); i++; }
        else { fn({ style: item, text: content[i + 1] }); i += 2; }
    }
}
function gridText(content){
    let t = '';
    eachRun(content, run => { if(run.text) t += run.text; });
    return t;
}
let afterClick = false;   // the last input was a hyperlink click
let promptIdx = -1;   // where the latest update's trailing `>` prompt starts in `out`, or -1
function snapshotGrids(){
    const snaps = [];
    for(const [id, lines] of grids)
        snaps.push(`\n[grid ${id}]\n` + lines.map(l => '|' + (l || '') + '|').join('\n') + '\n');
    if(promptIdx >= 0) out.splice(promptIdx, 0, ...snaps);   // before the prompt the echo continues
    else out.push(...snaps);
}

function collect(content){
    const tagged = [];   // other windows' lines: after the main window's text for the same update,
    let promptAt = -1;   // but before its trailing `>` prompt, which the command's echo continues
    let mainAdded = false;
    for(const m of pageMessages.splice(0)) tagged.push(`\n${m}\n`);   // sent to the page during the turn
    for(const win of content || []){
        if(showGrids && win.lines){
            const g = grids.get(win.id) || [];
            if(win.clear) g.length = 0;
            for(const ln of win.lines) g[ln.line] = gridText(ln.content || []);
            grids.set(win.id, g);
        }
        for(const para of win.text || []){
            if(tagWindows && mainWin !== null && win.id !== mainWin){
                let t = '';
                eachRun(para.content || [], run => {
                    if(run.text) t += run.text;
                    if(run.hyperlink) links.push({ win: win.id, value: run.hyperlink });
                });
                if(t) tagged.push(`\n[win ${win.id}] ` + t + '\n');
                continue;
            }
            mainAdded = true;
            if(!para.append) out.push('\n');
            const paraStart = out.length;
            let paraText = '';
            eachRun(para.content || [], run => {
                if(run.text) paraText += run.text;
                if(run.text) out.push(run.text);
                if(run.hyperlink) links.push({ win: win.id, value: run.hyperlink });
            });
            if(!para.append && paraText.trim() === '>') promptAt = paraStart - 1;
        }
    }
    // A link the story handled without touching the line input leaves the prompt as it was:  a fresh `>`
    // here keeps the click a step of its own in the transcript, as a story which re-prompts shows it.
    if(afterClick && promptAt < 0 && !mainAdded){
        afterClick = false;
        for(const t of tagged) out.push(t);
        out.push('\n');
        promptIdx = out.length;
        out.push('>');
        return;
    }
    afterClick = false;
    if(promptAt >= 0) out.splice(promptAt, 0, ...tagged);
    else for(const t of tagged) out.push(t);
    promptIdx = promptAt >= 0 ? promptAt + tagged.length : -1;
}

const pageMessages = [];   // what the story sent its web page since the last update
const links = [];   // every hyperlinked run of text printed, in order: { win, value }

let iface = null;
const glkote = global.GlkOte;
const origInit = glkote.init;
glkote.init = (i) => { iface = i; origInit(i); };
glkote.error = (msg) => {
    // Text printed just before the fault is still in Glk's buffers; flush it so the transcript shows
    // where the story was.
    const glkUpdate = glkote.update;
    glkote.update = (arg) => collect(arg.content);
    try { global.Glk.update(); } catch(e) { /* the VM may be too far gone to flush */ }
    glkote.update = glkUpdate;
    out.push(`\nGlulx fatal error: ${msg}\n`);
    finish();
};
glkote.update = (arg) => {
    // A window list comes with every change of layout: a grid no longer in it has closed.
    if(Array.isArray(arg.windows)){
        const live = new Set(arg.windows.map(w => w.id));
        for(const id of [...grids.keys()]) if(!live.has(id)) grids.delete(id);
        // A grid made shorter keeps only the rows it now has.
        for(const w of arg.windows)
            if(grids.has(w.id) && typeof w.gridheight === 'number' && grids.get(w.id).length > w.gridheight)
                grids.get(w.id).length = w.gridheight;
    }
    if(tagWindows && mainWin === null){
        // The main window is the one the player types into. Until it asks for input, hold the text,
        // so what other windows print before then is still told apart.
        const first = (arg.input || []).find(r => r.type === 'line' || r.type === 'char');
        if(!first){ heldContent.push(arg.content); }
        else {
            mainWin = first.id;
            for(const c of heldContent) collect(c);
            heldContent.length = 0;
            collect(arg.content);
        }
    } else collect(arg.content);
    if(arg.disable) return finish();                     // the story exited
    // A save or restore asks for a file: the next line names it (files live in the working directory).
    if(arg.specialinput && arg.specialinput.type === 'fileref_prompt'){
        if(inputLines.length === 0) return finish();
        const sp = arg.specialinput;
        const ref = global.Dialog.file_construct_ref(inputLines.shift().trim(), sp.filetype, sp.gameid || '');
        setImmediate(() => iface.accept({ type: 'specialresponse', gen: arg.gen, response: 'fileref_prompt', value: ref }));
        return;
    }
    const inputs = arg.input || [];
    const req = inputs.find(r => r.type);
    if(!req) return;
    if(req.type === 'line' && req.initial) out.push(`[initial: ${req.initial}]`);
    if(showGrids) snapshotGrids();
    if(inputLines.length === 0) return finish();
    const line = inputLines.shift();
    const page = /^@page\s(.*)$/.exec(line);
    if(page){
        setImmediate(() => global.window.bglWebPage.send(page[1]));
        return;
    }
    const click = /^@link\s+(\d+)(?:\s(.*))?$/.exec(line);
    if(click){
        const link = links[Number(click[1]) - 1];
        if(!link){ out.push(`\n[glulx-run: no hyperlink #${click[1]}]\n`); return finish(); }
        if(!inputs.some(r => r.id === link.win && r.hyperlink)){
            out.push(`\n[glulx-run: hyperlink #${click[1]} clicked with no hyperlink request pending]\n`);
            return finish();
        }
        const partial = (click[2] !== undefined && req.type === 'line') ? { [req.id]: click[2] } : undefined;
        afterClick = true;
        setImmediate(() => iface.accept({ type: 'hyperlink', gen: arg.gen, window: link.win, value: link.value, partial }));
        return;
    }
    const value = req.type === 'char' ? (line.length ? line[0] : 'return') : line;
    setImmediate(() => iface.accept({ type: req.type, gen: arg.gen, window: req.id, value }));
};

// The web page's half of <extensions/stdlib/webPage>, for a story that carries its signature
let lastGen = 0;
if(fs.readFileSync(story).includes('BGL-WEBPAGE/1')){
    const script = process.env.BGL_WEBPAGE_JS || path.join(quixeDir, '..', '..', 'media', 'bgl-webpage.js');
    glkote.extevent = (value) => setImmediate(() => iface.accept({ type: 'external', gen: lastGen, value }));
    const shown = glkote.update;
    glkote.update = (arg) => {
        lastGen = arg.gen;
        shown(arg);
    };
    console.warn = () => {};   // the page's own notes (no element to fill here)
    require(script);
    global.window.bglWebPage.onMessage((kind, target, body) => pageMessages.push(`[page: ${kind}${target ? ' ' + target : ''}] ${body}`));
    if(typeof global.jQuery.extend !== 'function') global.jQuery.extend = Object.assign;   // app.js's stand-in lacks it
    global.window.game_options = Object.assign({}, global.window.game_options, global.window.bglGameOptions);
}

new Q(0).init(story, () => {});
// Long-play runs (thousands of turns) need minutes; GLULX_RUN_TIMEOUT (ms) overrides.
setTimeout(() => { out.push('\n[glulx-run: timed out]\n'); finish(); }, Number(process.env.GLULX_RUN_TIMEOUT) || 240000).unref();
