/* Makes a video small enough for the 3DS, inside this browser (WebCodecs, through the Mediabunny library).
 *   const {file,note}=await Shrink(file,{to:'new'|'old',onStatus,stopped})
 * The picture is fitted into the 3DS screen and written as simple H.264, which the 3DS can read with the least work. */
{
const NPM=n=>'https://registry.npmjs.org/'+n, V='1.66.8';
const LIBS={mb:[NPM(`mediabunny/-/mediabunny-${V}.tgz`),2457117,{'dist/bundles/mediabunny.min.mjs':'js'}],
  ac3:[NPM(`@mediabunny/ac3/-/ac3-${V}.tgz`),1849576,{'dist/bundles/mediabunny-ac3.min.mjs':'js'}],
  aac:[NPM(`@mediabunny/aac-encoder/-/aac-encoder-${V}.tgz`),1730988,{'dist/bundles/mediabunny-aac-encoder.min.mjs':'js'}]};
const SIZES={new:{w:400,h:240,fps:30,rate:600e3,codec:'avc1.42C01E'},old:{w:240,h:136,fps:15,rate:220e3,codec:'avc1.42C015'}};
let lib=null;
const open=async tell=>{
  if(lib) return lib;
  const get=async(n,t)=>new TextDecoder().decode((await NpmFiles(n+'-'+V,[LIBS[n]],t||(()=>{}))).js), url=t=>URL.createObjectURL(new Blob([t],{type:'text/javascript'}));
  const core=url(await get('mb',tell)), M=await import(core), more=async n=>import(url((await get(n)).replace(/from *"mediabunny"/g,'from"'+core+'"')));
  return lib={M,more};
};
/* collects the finished file in pieces, so that a long film does not need one huge block of memory */
function collector(){
  const parts=[];let head=null,end=0;
  return {stream:new WritableStream({write({data,position}){
      if(!head){head=data.slice();end=head.length;if(position) throw Error('unexpected start');return}
      if(position+data.length<=head.length){head.set(data,position);return}   /* the size at the front, filled in last */
      if(position!==end) throw Error('unexpected order');
      parts.push(new Blob([data]));end+=data.length;}}),
    file:name=>new File([head,...parts],name,{type:'video/mp4'})};
}
self.Shrink=async(file,{to='new',onStatus=()=>{},stopped=()=>false})=>{
  if(!self.VideoEncoder||!self.VideoDecoder) throw Error('This browser cannot shrink videos. Chrome or Edge can.');
  const S=SIZES[to], {M,more}=await open((a,b)=>onStatus({step:'load',done:a,total:b}));
  const input=new M.Input({source:new M.BlobSource(file),formats:M.ALL_FORMATS});
  let out=null;
  const quit=()=>{if(stopped()) throw Error('Stopped.');};
  try{
    if(!await input.canRead()) throw Error('This video file could not be read.');
    const V=await input.getPrimaryVideoTrack(), A=await input.getPrimaryAudioTrack();
    if(!V) throw Error('There is no picture in this file.');
    const dw=await V.getDisplayWidth(), dh=await V.getDisplayHeight(), vc=await V.getCodec(), ac=A&&await A.getCodec();
    const len=await V.computeDuration(), start=Math.min(await V.getFirstTimestamp(),A?await A.getFirstTimestamp():1e9);
    const st=await V.computePacketStats(200), fps=st.averagePacketRate||30, ch=A?await A.getNumberOfChannels():0;
    const mp4=/\.(mp4|m4v|mov|3gp)$/i.test(file.name), fits=dw<=S.w&&dh<=S.h&&fps<=S.fps*1.05;
    if(mp4&&fits&&vc==='avc'&&(!A||ac==='aac'||ac==='mp3')&&file.size*8/Math.max(1,len)<(S.rate+160e3)*1.4) return {file,note:'It is already the right size.'};
    if(!await V.canDecode()) throw Error('This browser cannot read the picture ('+(vc||'unknown format')+').');
    const k=Math.min(1,S.w/dw,S.h/dh), w=Math.max(16,Math.round(dw*k/8)*8), h=Math.max(16,Math.round(dh*k/8)*8);
    const rate=Math.round(S.rate*Math.max(.35,w*h/(S.w*S.h)));
    const vs=new M.VideoSampleSource({codec:'avc',bitrate:rate,fullCodecString:S.codec,keyFrameInterval:4,bitrateMode:'variable',latencyMode:'quality'});
    const box=collector();
    out=new M.Output({format:new M.Mp4OutputFormat({fastStart:false}),target:new M.StreamTarget(box.stream,{chunked:true,chunkSize:4<<20})});
    const step=Math.max(1/fps,1/S.fps);
    out.addVideoTrack(vs);
    /* sound: AAC in stereo is kept as it is, anything else becomes AAC in stereo */
    let as=null,copy=false;
    if(A){
      copy=ac==='aac'&&ch<=2;
      if(!copy){
        if(ac==='ac3'||ac==='eac3') (await more('ac3')).registerAc3Decoder();
        if(!await A.canDecode()) throw Error('This browser cannot read the sound ('+(ac||'unknown format')+').');
        const c={numberOfChannels:Math.min(2,ch),sampleRate:await A.getSampleRate(),bitrate:128e3};
        if(!await M.canEncodeAudio('aac',c)) (await more('aac')).registerAacEncoder();
        as=new M.AudioSampleSource({codec:'aac',bitrate:128e3});
      }else as=new M.EncodedAudioPacketSource('aac');
      out.addAudioTrack(as);
    }
    await out.start();
    const cv=document.createElement('canvas'); cv.width=w; cv.height=h; const g=cv.getContext('2d',{alpha:false}); g.imageSmoothingQuality='high';
    let failed=null, told=0; const ok=()=>{quit(); if(failed) throw failed;};
    const picture=async()=>{
      let next=-1e9;
      for await(const s of new M.VideoSampleSink(V).samples()){
        try{
          ok(); const t=s.timestamp-start;
          if(t<next-.25*step) continue;            /* thin out to the frame rate the 3DS manages */
          next=(t-next>step?t:next)+step;
          s.draw(g,0,0,w,h);
          const f=new M.VideoSample(cv,{timestamp:Math.max(0,t),duration:step}); await vs.add(f); f.close();
          if(performance.now()-told>250){ told=performance.now(); onStatus({step:'shrink',at:t,len:len-start,picture:cv}); }
        }finally{ s.close(); }
      }
      vs.close();
    };
    const noise=async()=>{
      if(!A) return;
      if(copy){
        const cfg=await A.getDecoderConfig(); let first=true;
        for await(const p of new M.EncodedPacketSink(A).packets()){ ok(); const t=p.timestamp-start; if(t<0) continue; await as.add(p.clone({timestamp:t}),first?{decoderConfig:cfg}:undefined); first=false; }
      }else for await(const s of new M.AudioSampleSink(A).samples()){
        try{
          ok(); const n=s.numberOfFrames, C=s.numberOfChannels, O=Math.min(2,C), d=new Float32Array(n*O), x=new Float32Array(n);
          for(let c=0;c<C;c++){
            s.copyTo(x,{planeIndex:c,format:'f32-planar'});
            for(let o=0;o<O;o++){                  /* film sound: the middle speaker carries the speech */
              const m=C<=2?(c===o?1:0):c===o?.6:c===2?.6:C>=6&&c>=4&&(c&1)===o?.3:0;
              if(m) for(let i=0,b=o*n;i<n;i++) d[b+i]+=x[i]*m;
            }
          }
          if(C>2) for(let i=0;i<d.length;i++) d[i]=Math.max(-1,Math.min(1,d[i]));
          const f=new M.AudioSample({data:d,format:'f32-planar',numberOfChannels:O,sampleRate:s.sampleRate,timestamp:Math.max(0,s.timestamp-start)});
          await as.add(f); f.close();
        }finally{ s.close(); }
      }
      as.close();
    };
    const both=await Promise.allSettled([picture(),noise()].map(p=>p.catch(e=>{failed=failed||e;throw e})));
    if(both.some(b=>b.status==='rejected')) throw failed;
    await out.finalize(); out=null;
    const res=box.file(file.name.replace(/\.[^.]*$/,'')+'.mp4');
    if(mp4&&fits&&vc==='avc'&&res.size>=file.size) return {file,note:'It is already small.'};
    return {file:res,note:''};
  }finally{ if(out) try{await out.cancel()}catch(e){} input.dispose(); }
};
}
