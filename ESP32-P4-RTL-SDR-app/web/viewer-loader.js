// CSP permits only same-origin script elements. Successfully executed parts
// are never inserted again, including while an existing request is delayed.
(()=>{
  'use strict';
  const tag=document.currentScript;
  const panel=document.getElementById('viewerStartup');
  if(!tag||!panel||panel.dataset.started)return;
  panel.dataset.started='1';
  const message=panel.querySelector('[role=status]');
  const parts=tag.dataset.parts.split(' ');
  let index=0;
  const delay=ms=>new Promise(resolve=>setTimeout(resolve,ms));
  async function load(){
    for(;index<parts.length;index++){
      const source=parts[index];
      if(!/^\/viewer-part\.js\?v=[0-9a-f]{16}$/.test(source))throw Error('Invalid viewer version');
      for(let attempt=1;;attempt++){
        message.textContent=(attempt===1?'Loading viewer':'Retrying download')+' · '+(index+1)+' / '+parts.length;
        const script=document.createElement('script');
        script.src=source;
        const slow=setTimeout(()=>{message.textContent='Still loading · retry if the connection was lost';},6500);
        let transferred;
        try{
          transferred=await new Promise(resolve=>{
            script.onload=()=>resolve(true);script.onerror=()=>resolve(false);
            document.head.append(script);
          });
        }finally{clearTimeout(slow);}
        // A runtime error may have partially executed this classic script.
        // Offer a fresh document in that case rather than replaying its setup.
        if(transferred&&script.dataset.executed!=='1')throw Error('Viewer could not start');
        script.remove();
        if(transferred)break;
        if(attempt===3)throw Error('Download interrupted');
        await delay(attempt*250);
      }
    }
    panel.remove();
  }
  load().catch(error=>{message.textContent=error.message+' · reload to retry';});
})();
