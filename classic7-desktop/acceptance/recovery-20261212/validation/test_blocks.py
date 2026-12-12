"""Exercise the production SM1 slot and PL080 transfer functions.
The small harnesses replace only the surrounding board and audio sources.
No saved music, iPod payload or running machine is required.
"""
from pathlib import Path
import os,sys,subprocess
here=Path(__file__).resolve().parent
def main(compiler,tmp):
    tmp=Path(tmp).resolve()
    def extract(text,start,stop):
        i=text.index(start)
        return text[i:text.index(stop,i)]
    def run(name,mode=None):
        test=tmp/('test-'+name+'.exe')
        subprocess.run([compiler,'-Wall','-O2','-Wno-unused-function','-Wno-misleading-indentation','-I'+str(tmp),str(here/('test_'+name+'.c')),'-o',str(test)],cwd=tmp,check=True)
        env=dict(os.environ,SM1ENGINE_NSLOTS='2',CLASSIC7_DMA_COMPARE='1',TEMP=str(tmp),TMP=str(tmp))
        for k in (['1','0'] if mode else ['1']):
            env['CLASSIC7_DMA_CACHE']=k
            subprocess.run([str(test)],cwd=tmp,env=env,check=True)
    sm1=(tmp/'sm1.c').read_text(encoding='utf8')
    body=extract(sm1,'#define SM1_ENGINE_DESC','static bool sm1_engine_on(')
    body+=extract(sm1,'static unsigned sm1_engine_nslots(', 'static void sm1_engine_desc_update(')
    body+=extract(sm1,'static void sm1_engine_desc_update(', '\n}\n')+'\n}\n'
    body+=extract(sm1,'#define SM1_ENGINE_FRAME_NS','static void sm1_engine_done(')
    (tmp/'sm1_test.inc').write_text(body,encoding='utf8')
    run('sm1')
    dma=(tmp/'pl080.c').read_text(encoding='utf8')
    (tmp/'dma_config.inc').write_text(extract(dma,'#define PL080_CONF_E','#define PL080_CCTRL_SI'),encoding='utf8')
    (tmp/'dma_transfer.inc').write_text(extract(dma,'static void pl080_update','static uint64_t pl080_read_inner'),encoding='utf8')
    run('dma',True)
if __name__=='__main__':main(*sys.argv[1:])