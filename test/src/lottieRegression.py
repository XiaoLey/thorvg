import sys
import json
import tempfile
import os
import subprocess
from pathlib import Path as P

# Compile lottieProbe.cpp with DIAGNOSTICS and run this script with the
# absolute path of that executable. Each input has an independent timeout.
exe = P(sys.argv[1]).resolve()
tmp = tempfile.TemporaryDirectory()
previous = os.getcwd()
os.chdir(tmp.name)

def fx(ty,*args):
 return dict(ty=ty,ef=[dict(v=dict(k=k)) for k in args],en=1,mn="test",nm="test",ix=7)
fill=fx(21,0,0,[0,1,0,1],0,0,0,1)
late={k:fill[k] for k in ('ef','en','mn','nm','ix','ty')}
def case(name,ef=[],ddd=False,exp='',opacity='',rot=0):
 ks=dict(p=dict(k=[0,0]),a=dict(k=[0,0]),s=dict(k=[100,100]),o=dict(k=100),r=dict(k=rot))
 if exp:ks['p'].update(x=exp)
 if opacity:ks['o'].update(x=opacity)
 layer=dict(ty=1,ind=3,ip=0,op=10,sw=16,sh=16,sc='#ff0000',ef=ef)
 if ddd:
  ks.pop('r');ks.update(rx=dict(k=60),ry=dict(k=0),rz=dict(k=0),**{'or':dict(k=[0,0,0])})
  if ddd==1:layer.update(ddd=1)
 layer.update(ks=ks)
 if ddd:layer.update(ddd=1)
 doc=dict(v='5.7.0',w=64,h=64,fr=10,ip=0,op=10,layers=[layer])
 P(name+'.json').write_text(json.dumps(doc,separators=(',',':')))
case('plain');case('fill',[fill]);case('late',[late]);case('off',[dict(late,en=0)])
case('early3',ddd=1);case('late3',ddd=2)
case('unknown',[fill,fx(999),late]);case('disabled',[dict(fx(999),en=0)])
for n,x in dict(ok='[40,0]',error='time>0.2?bad():[40,0]',empty='undefined',nan='[NaN,0]',dim='[1]',leak='typeof temp=="undefined"?[40,0]:[0,0];temp=1',wiggle='wiggle(2,5)',comp='[thisComp.width-24,thisLayer.index-3]',loop='loopOut("cycle")').items():case(n,exp='var $bm_rt='+x+';')
case('scalar',opacity='var $bm_rt=50;')

def modify(name,fn):
 p=P(name+'.json')
 d=json.loads(p.read_text());fn(d,d['layers'][0]);p.write_text(json.dumps(d))
custom=dict(ef=[dict(v=dict(k=40),mn='slider',nm='slider',ty=0)],ix=1,en=1,nm='Control',ty=5)
case('controller',[custom],exp='var $bm_rt=[effect("Control")("slider")[0],0];')
case('byindex',[custom],exp='var $bm_rt=[effect(1)(1)[0],0];')
case('unused',[custom])
case('budget',exp='var $bm_rt=[40,0];if(time>0.3)while(true){}')
case('recursive',exp='function f(){return f();}var $bm_rt=f();')
case('random',exp='var $bm_rt=[random()*40,0];')
case('badresult',exp='var $bm_rt=thisLayer;')
case('many',[dict(fx(999),ix=i) for i in range(40)])
case('nested',[fx(999)],exp='var $bm_rt=[time*100,0];')
def nest(d,l):
 d['assets']=[dict(id='sub',layers=[l])]
 d['layers']=[dict(ty=0,refId='sub',ind=1,ip=0,op=10,st=1,w=64,h=64,ks=json.loads(P('plain.json').read_text())['layers'][0]['ks'])]
modify('nested',nest)
case('parse')
modify('parse',lambda d,l:d.pop('layers'))
for name,code in [('loopin','loopIn()'),('loopout','loopOut()'),('at','valueAtTime(0.6)')]:
 case(name,exp='var $bm_rt='+code+';')
 modify(name,lambda d,l:l['ks']['p'].update(a=1,k=[dict(t=2,s=[0,0],o=dict(x=0.3,y=0.3),i=dict(x=0.7,y=0.7)),dict(t=6,s=[40,0])]))
case('keyfill',[fill])
modify('keyfill',lambda d,l:l['ef'][0]['ef'][2].update(v=dict(a=1,k=[dict(t=0,s=[0,1,0,1],h=1),dict(t=5,s=[0,0,1,1])])))
case('tint',[fx(20,[0,1,0],[0,1,0],100)])
case('tritone',[fx(23,[0,1,0],[0,1,0],[0,1,0],0)])
case('blur',[fx(29,8,1,0)])
case('shadow',[fx(25,[0,0,1,1],255,90,32,1)])
case('stroke',[fx(22,1,1,0,[0,1,0],2,0,1,0,100)])
modify('stroke',lambda d,l:l.update(masksProperties=[dict(inv=False,mode='n',pt=dict(k=dict(i=[[0,0],[0,0]],o=[[0,0],[0,0]],v=[[0,8],[16,8]],c=False)),o=dict(k=100))]))
case('parent',ddd=2)
def parent(d,l):
 l['parent']=4
 par=json.loads(P('plain.json').read_text())['layers'][0]
 par.update(ty=3,ind=4);par['ks']['p']['k']=[32,0];d['layers'].append(par)
modify('parent',parent)
case('chain',[fx(21,0,0,[0,0,1,1],0,0,0,1),fx(999),late])
def chain(d,l):
 other=json.loads(P('plain.json').read_text())['layers'][0]
 other.update(ind=5);other['ks']['p']['k']=[32,0];d['layers'].append(other)
modify('chain',chain)
case('neg',exp='var $bm_rt=$bm_neg([-40,0]);')
case('path')
def path(d,l):
 l.update(ty=4,shapes=[dict(ty='sh',ks=dict(k=dict(i=[[0,0]]*4,o=[[0,0]]*4,v=[[0,0],[16,0],[16,16],[0,16]],c=True),x='var $bm_rt=value;')),dict(ty='fl',c=dict(k=[0,1,0,1]),o=dict(k=100))])
modify('path',path)
case('badpath')
modify('badpath',path)
modify('badpath',lambda d,l:l['shapes'][0]['ks'].update(x='var $bm_rt=thisLayer;'))
case('rot',rot=90)
modify('rot',lambda d,l:l['ks']['p'].update(k=[16,0]))
case('box',[dict(custom,mn='ADBE Box Blur2')])
case('zerobox',[dict(custom,mn='ADBE Box Blur2',ef=[dict(ty=0,v=dict(k=0))])])
case('latefail',exp='if(time<0.3)var $bm_rt=[40,0];')

case('heap',exp='var a=[];while(true){a.push([1,2,3,4]);}')
case('stale',exp='var $bm_rt=time>0.2?[40,0]:[0,0];')
case('localized',[dict(custom,nm='位置')],exp='var $bm_rt=[effect("位置")(1)[0],0];')
case('invisible',[fx(999)],opacity='var $bm_rt=0;')
def run(*args):
    result = subprocess.run([exe,*args], capture_output=True, text=True, timeout=8)
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return [line.split() for line in result.stdout.splitlines()]

frames = {}
for p in sorted(P().glob('*.json')):
    rows = run(p,'0','5','2','5','0')
    assert len(rows)==5 and rows[0]==rows[4] and rows[1]==rows[3], (p,rows)
    frames[p.stem] = rows

def row(name, i=0):
    return frames[name][i]

def issue(name, code, i=0):
    assert row(name,i)[5].startswith(str(code)+'/'), (name,row(name,i))

assert row('late') == row('fill') == row('path')
assert row('fill')[2:] == ['256','ff00ff00','00000000']
assert row('plain') == row('off') == row('disabled') == row('unused') == row('zerobox')
assert row('plain')[3] == 'ff0000ff' and row('rot')[2:]==row('plain')[2:]
assert row('early3') == row('late3') and row('late3')[2]=='128'
assert row('parent')[2]=='128' and row('parent')[1]!=row('late3')[1]
assert row('chain')[2:5]==['512','ff00ff00','ff0000ff']
assert row('chain')[5]=='1/3/7/999/0.00'
assert row('keyfill',1)[3]=='ffff0000' and row('keyfill',2)[3]=='ff00ff00'
assert row('tint')[3]==row('tritone')[3]=='fe00fe00'
assert row('shadow')[4]=='ffff0000' and int(row('blur')[2])>256
assert row('stroke')[2:4]==['64','ff00ff00']
assert row('invisible')[2:] == ['0','00000000','00000000']
assert row('scalar')[3]=='7f00007f'
assert row('ok')[2:]==['256','00000000','ff0000ff']
for name in ('comp','leak','at','controller','localized','byindex','neg'):
    assert frames[name]==frames['ok'],(name,frames[name])
assert row('nested',1)[4:] == ['ff0000ff','1/3/7/999/5.00']
assert row('nested')[2:] == ['0','00000000','00000000']
assert row('wiggle',2)[1]!=row('wiggle')[1] and len(row('wiggle',2))==5
assert row('random',1)[1]!=row('random')[1] and len(row('random'))==5
assert row('stale',1)[1]==row('ok')[1] and row('stale',2)[1]==row('plain')[1]
assert len(row('many'))==37 and row('many')[-1].startswith('5/')
issue('badpath',2)
for name in ('badresult','nan','dim','empty'):
    issue(name,7)
issue('recursive',2)
for name in ('error','latefail','budget'):
    assert row(name)==row('ok') and row(name,2)==row('ok',2)
issue('error',2,1)
issue('latefail',7,1)
issue('budget',3,1)
issue('heap',3)
issue('box',1)
issue('unknown',1)
issue('parse',0)
before,mid,end,after = run('loopin.json','0','4','6','8')
assert before[1]==mid[1] and end[1]==after[1]==row('ok')[1]
before,mid,end,after = run('loopout.json','0','4','6','8')
assert before[1]==row('plain')[1] and mid[1]==after[1] and end[1]==row('ok')[1]
run('--isolation')
print(len(frames),'fixtures passed, including repeat seeking, plus concurrent cancellation and reload')
os.chdir(previous)
tmp.cleanup()
