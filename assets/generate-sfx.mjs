// Original procedural BlastIRC sounds, dedicated to CC0 1.0 Universal.
// Regenerate: node assets/generate-sfx.mjs /path/to/ffmpeg [cue ...]
// All imported cues are documented in sfx/LICENSE and left untouched.
import {mkdirSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {fileURLToPath} from 'node:url';
import path from 'node:path';
const rate=44100, tau=2*Math.PI;
let seed=0xb1a57;
function noise(){seed^=seed<<13;seed^=seed>>>17;seed^=seed<<5;return (seed>>>0)/2147483648-1;}
function smooth(t){t=Math.max(0,Math.min(1,t));return t*t*(3-2*t);}
const output=path.join(path.dirname(fileURLToPath(import.meta.url)),'sfx');
mkdirSync(output,{recursive:true});
const ffmpeg=process.argv[2]||process.env.FFMPEG_BIN||'ffmpeg';
const definitions={boom:1.45,rumble:2.4,ding:1.3,blip:.25,tick:.12,whoosh:.65,click:.13,pop:.3,hush:.7,power_down:1.4,keytap:.042,keytap_space:.048,keytap_delete:.034,keytap_delete_word:.041,felt_send:.084,felt_receive:.114,felt_mention:.210};
const noiseOnlyCues=new Set(['ding','tick','click']);
const typing={
    keytap:             {board:1570,body:.205,decay:1,cap:2160,damping:.96,low:890,high:2480,release:13},
    keytap_space:       {board:540,body:.125,decay:2.9,cap:1330,damping:1.15,low:985,high:2250,release:13,wire:6.3},
    keytap_delete:      {board:800,body:.17,decay:1.6,cap:1580,damping:1.1,low:1030,high:2290,release:12,wire:4.8,wireGain:.55},
    keytap_delete_word: {board:218,cap:609,release:21,lift:10},
};
// Time in milliseconds. One impact excites several damped, inharmonic modes.
function mode(t,hz,decay){return Math.sin(tau*.001*hz*t)*Math.exp(-t/decay);}
function thock(t,{board,body,decay,cap,damping,low,high,release,wire,wireGain=1},stem,edge){
    // Light stem travel, then a short plastic impact over a quieter case resonance.
    const hit=t-2.3;
    let x=(.035*stem+.012*edge)*Math.exp(-t/3)+.008*mode(t,1460,1.1);
    if(hit>=0){
        x+=body*mode(hit,board,decay)+.28*mode(hit,cap,damping)
           -.14*mode(hit,low,1.15)-.27*mode(hit,high,.83)
           +(.10*stem+.14*edge)*Math.exp(-hit/1.1)*smooth(hit/.12)
           +.025*mode(hit,cap*.72,6.1)+(.038*stem+.015*edge)*Math.exp(-hit/20);
    }
    // Backspace has a shorter, lighter stabilizer contact than the spacebar.
    if(wire&&hit>=wire){
        const s=hit-wire;
        x+=wireGain*(.050*mode(s,cap,1.35)+.033*mode(s,2200,1.1)+.065*edge*Math.exp(-s/1.15)*smooth(s/.15));
    }
    const up=t-release;
    if(up>=0)x+=.014*mode(up,cap*.86,7)+.011*mode(up,1610,8)+.02*edge*Math.exp(-up/8)*smooth(up/.13);
    return 1.12*x;
}
function deleteWord(t,{board,cap,release,lift},stem,edge){
    // Word deletion lifts into the contact instead of striking down.
    const hit=lift-t;
    let x=(.12*stem+.05*edge)*Math.exp(-t/3)+.055*mode(t,1460,1.1);
    if(hit>=0){
        x+=.24*mode(hit,board,5.7)+.13*mode(hit,board*1.63,3.8)
           +.14*mode(hit,cap,3.4)+.09*mode(hit,cap*1.74,2)+.052*mode(hit,2150,1.25)
           +(.21*stem+.26*edge)*Math.exp(-hit/1.5)*smooth(hit/.12);
    }
    const up=t-release;
    if(up>=0)x+=.044*mode(up,cap*1.28,2.1)+.033*mode(up,1610,1.7)+.12*edge*Math.exp(-up/1.7)*smooth(up/.13);
    return .82*x;
}
const feltCues={
    felt_send:    {pitch:659.255,attack:.011,damping:58,peak:-11},
    felt_receive: {pitch:523.251,attack:.015,damping:44,peak:-9},
    felt_mention: {pitch:391.995,attack:.018,damping:42,peak:-11},
};
function renderFelt(samples,note,duration){
    let peak=0;
    for(let i=0;i<samples.length;i++){
        const t=i/rate,u=t/duration;
        const envelope=smooth(t/note.attack)*Math.exp(-t*note.damping)*(1-smooth((u-.82)/.18));
        const value=Math.sin(tau*note.pitch*t)*envelope;
        samples[i]=value;
        peak=Math.max(peak,Math.abs(value));
    }
    const gain=10**(note.peak/20)/peak;
    for(let i=0;i<samples.length;i++)samples[i]*=gain;
}
const selected=new Set(process.argv.slice(3));
for(const name of selected){
    if(!Object.hasOwn(definitions,name)||noiseOnlyCues.has(name))throw new Error(`Not an original cue: ${name}`);
}
for(const [name,duration] of Object.entries(definitions)){
    const samples=Math.ceil(duration*rate);
    if(noiseOnlyCues.has(name)||(selected.size&&!selected.has(name))){
        // Preserve the deterministic noise stream across imported and retired cue slots.
        for(let i=0;i<samples;i++)noise();
        continue;
    }
    const tap=typing[name];
    const renderTap=tap?.lift ? deleteWord : thock;
    const felt=feltCues[name];
    const mono=new Float64Array(samples);
    if(name==='felt_mention'){
        const lead=definitions.felt_receive;
        const split=Math.ceil(lead*rate);
        renderFelt(mono.subarray(0,split),feltCues.felt_receive,lead);
        renderFelt(mono.subarray(split),felt,duration-lead);
    }else if(felt){
        renderFelt(mono,felt,duration);
    }
    let phase=0,filtered=0,slow=0,fast=0;
    for(let i=0;!felt&&i<samples;i++){
        const t=i/rate,u=t/duration;
        const n=noise();
        filtered+=(n-filtered)*.11;slow+=(n-slow)*.008;
        const edge=smooth(t/(tap ? .00045 : .008))*(1-smooth((u-.82)/.18));
        let value=0;
        switch(name){
        case 'boom':{
            const f=31+92*Math.exp(-t*12);phase+=tau*f/rate;
            value=(Math.sin(phase)*Math.exp(-t*4.7)*.85+slow*Math.exp(-t*2.7)*2.5+filtered*Math.exp(-t*15)*.65)*smooth(t/.012);
            break;}
        case 'rumble':{
            const swell=smooth(t/.22)*(1-smooth((u-.5)/.5));
            value=(slow*2.4+Math.sin(tau*31*t)*.23+Math.sin(tau*43*t+Math.sin(t*3))*.13+Math.sin(tau*(94*t-12*t*t))*.06)*swell;
            break;}
        case 'blip':
            phase+=tau*(650+350*smooth(t/.14))/rate;
            value=(Math.sin(phase)+Math.sin(phase*2)*.12)*.3*Math.pow(Math.sin(Math.PI*u),2);
            break;
        case 'whoosh':{
            phase+=tau*(1000-550*smooth(u))/rate;
            const reverse=Math.pow(Math.sin(Math.PI*u),2);
            value=(filtered*.48+Math.sin(phase)*.07)*reverse;
            break;}
        case 'pop':
            phase+=tau*(130+620*Math.exp(-t*25))/rate;
            value=(Math.sin(phase)*.5+filtered*.12)*Math.exp(-t*19)*smooth(t/.006);
            break;
        case 'hush':
            value=(filtered*.28+slow*.8)*smooth(t/.07)*Math.exp(-t*5);
            break;
        case 'power_down':
            phase+=tau*(32+230*Math.exp(-t*3.1))/rate;
            value=(Math.sin(phase)*.33+Math.sin(phase*2)*.08+slow*.12)*smooth(t/.055)*Math.exp(-t*2.1);
            break;
        case 'keytap':
        case 'keytap_space':
        case 'keytap_delete':
        case 'keytap_delete_word':
            fast+=(n-fast)*.45;
            value=renderTap(t*1000,tap,filtered-slow,fast-filtered);
            break;
        }
        mono[i]=value*edge;
    }
    // A small stereo room adds space to event cues; typing taps and felt notes stay dry.
    const stereo=Buffer.alloc(samples*8);
    const taps=tap||felt?[]:[[.057,.16],[.113,.10],[.193,.055],[.317,.025]];
    for(let i=0;i<samples;i++){
        if(felt){
            const sample=mono[i];
            stereo.writeFloatLE(sample,i*8);
            stereo.writeFloatLE(sample,i*8+4);
            continue;
        }
        let left=mono[i],right=mono[i]*.96;
        for(const [delay,gain] of taps){
            const l=i-Math.round(delay*rate),r=i-Math.round((delay+.007)*rate);
            if(l>=0)left+=mono[l]*gain;
            if(r>=0)right+=mono[r]*gain;
        }
        const tail=1-smooth((i/samples-.9)/.1);
        stereo.writeFloatLE(Math.tanh(left)*.72*tail,i*8);
        stereo.writeFloatLE(Math.tanh(right)*.72*tail,i*8+4);
    }
    const destination=path.join(output,`${name}.ogg`);
    const result=spawnSync(ffmpeg,['-hide_banner','-loglevel','error','-y','-f','f32le','-ar',String(rate),'-ac','2','-i','pipe:0','-c:a','libvorbis','-q:a','5',...(tap||felt ? ['-fflags','+bitexact'] : []),'-metadata','artist=BlastIRC original synthesis','-metadata','license=CC0-1.0','-metadata',`title=BlastIRC ${name}`,destination],{input:stereo,encoding:'utf8',maxBuffer:1024*1024});
    if(result.error)throw result.error;
    if(result.status!==0)throw new Error(`${name}: ${result.stderr}`);
    console.log(destination);
}
