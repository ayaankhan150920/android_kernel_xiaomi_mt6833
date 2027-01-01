# Rename the maintainer inside a finished, signed A/B ROM zip. Needs rom.zip, system.img, vbmeta_system.img (from probe.py)
import zipfile,struct,hashlib,bz2,lzma,sys,os,re,base64,subprocess as sp,time,json,zlib,shutil
import update_metadata_pb2 as um
OLD,NEW=b'ro.lunaris.maintainer=Anas Vhora\n',b'ro.lunaris.maintainer=Nalla_admi\n'; OUT=sys.argv[1]; assert len(OLD)==len(NEW)
sha=lambda b:hashlib.sha256(b).digest()
def run(*a,**k): return sp.run(a,check=True,stdout=sp.PIPE,**k).stdout
def need(ok,what):
    print('ok  ' if ok else 'BAD ',what,flush=True)
    if not ok: sys.exit('stopped: '+what)
# ---- AVB ----
class VB:
    def __init__(s,b):
        s.b=bytearray(b); need(b[:4]==b'AVB0','vbmeta magic'); s.auth,s.aux,s.alg,s.ho,s.hs,s.so,s.ss=struct.unpack('>QQIQQQQ',b[12:64]); s.n=256+s.auth+s.aux
    def signed(s): return bytes(s.b[:256]+s.b[256+s.auth:s.n])
    def check(s,key):
        if s.alg==0: return True
        need(s.alg==1,'AVB algorithm is SHA256_RSA2048'); h=sha(s.signed())
        return h==bytes(s.b[256+s.ho:256+s.ho+s.hs]) and run('openssl','dgst','-sha256','-sign',key,input=s.signed())==bytes(s.b[256+s.so:256+s.so+s.ss])
    def sign(s,key):
        if s.alg==0: return
        s.b[256+s.ho:256+s.ho+s.hs]=sha(s.signed()); s.b[256+s.so:256+s.so+s.ss]=run('openssl','dgst','-sha256','-sign',key,input=s.signed())
    def tree(s,name):
        o=256+s.auth; do,ds=struct.unpack('>QQ',s.b[96:112]); p=o+do; e=p+ds
        while p<e:
            tag,n=struct.unpack('>QQ',s.b[p:p+16])
            if tag==1:
                v,img,to,ts,db,hb,roots,fo,fs=struct.unpack('>LQQQLLLQQ',s.b[p+16:p+16+56]); alg=bytes(s.b[p+72:p+104]).rstrip(b'\0').decode(); nl,sl,rl,fl=struct.unpack('>LLLL',s.b[p+104:p+120]); q=p+180
                nm=bytes(s.b[q:q+nl]).decode()
                if nm==name: return dict(img=img,to=to,ts=ts,roots=roots,fo=fo,fs=fs,alg=alg,salt=bytes(s.b[q+nl:q+nl+sl]),rpos=q+nl+sl,rl=rl,root=bytes(s.b[q+nl+sl:q+nl+sl+rl]),db=db,hb=hb)
            p+=16+n
        sys.exit('no hashtree for '+name)
def mktree(d,t):
    need((t['db'],t['hb'])==(4096,4096) and t['alg'] in('sha1','sha256'),'tree format'); H=getattr(hashlib,t['alg']); pad=b'\0'*(32-H().digest_size); lev=[]; cur=memoryview(d)[:t['img']]; salt=t['salt']
    while 1:
        base=H(salt); o=bytearray()
        for i in range(0,len(cur),4096): h=base.copy(); h.update(cur[i:i+4096]); o+=h.digest()+pad
        if len(cur)==4096: root=bytes(o[:H().digest_size]); break
        o+=b'\0'*(-len(o)%4096); lev.append(bytes(o)); cur=memoryview(lev[-1])
    return b''.join(reversed(lev)),root
def mkfec(d,t):
    if not t['fs']: return b''
    open('fec.in','wb').write(memoryview(d)[:t['to']+t['ts']]); run('bin/fec','--encode','--roots',str(t['roots']),'fec.in','fec.out'); f=open('fec.out','rb').read(); return f[:t['fs']]
KEY='avbkey.pem'
sysi=bytearray(open('system.img','rb').read()); orig=bytes(sysi); foot=sysi[-64:]; need(foot[:4]==b'AVBf','system has an AVB footer')
osz,vo,vs=struct.unpack('>QQQ',foot[12:36]); v=VB(sysi[vo:vo+vs]); t=v.tree('system'); vbs=open('vbmeta_system.img','rb').read(); w=VB(vbs); wt=w.tree('system')
print('system: fs',osz,'tree',t['to'],t['ts'],'fec',t['fo'],t['fs'],'alg',v.alg,'| vbmeta_system alg',w.alg)
need(t['root']==wt['root'] and t['salt']==wt['salt'],'vbmeta_system names the same system tree'); need(v.check(KEY),'system footer signature'); need(w.alg==1 and w.check(KEY),'vbmeta_system signature with the AVB test key')
tr,root=mktree(sysi,t); need(root==t['root'] and tr==orig[t['to']:t['to']+t['ts']],'my hash tree equals the original one'); need(mkfec(sysi,t)==orig[t['fo']:t['fo']+t['fs']],'my FEC data equals the original one')
need(orig.count(OLD)==1,'old name is there exactly once'); at=orig.find(OLD); need(at<osz,'inside the file system'); sysi[at:at+len(NEW)]=NEW
tr,root=mktree(sysi,t); sysi[t['to']:t['to']+t['ts']]=tr; sysi[t['fo']:t['fo']+t['fs']]=mkfec(sysi,t)
need(len(root)==t['rl']==wt['rl'],'root size'); v.b[t['rpos']:t['rpos']+t['rl']]=root; v.sign(KEY); sysi[vo:vo+vs]=v.b; w.b[wt['rpos']:wt['rpos']+wt['rl']]=root; w.sign(KEY); need(v.check(KEY) and w.check(KEY),'new AVB signatures'); need(len(sysi)==len(orig) and len(w.b)==len(vbs),'sizes unchanged')
os.makedirs('new',exist_ok=True); open('new/system.img','wb').write(sysi); open('new/vbmeta_system.img','wb').write(w.b)
print('changed 4K blocks in system:',sum(orig[i:i+4096]!=sysi[i:i+4096] for i in range(0,len(orig),4096)),'at',at)
for n,im in(('system','new/system.img'),('vbmeta_system','new/vbmeta_system.img')): print(run('bin/avbtool','info_image','--image',im).decode().split('Descriptors')[0][:600])
newimg={'system':bytes(sysi),'vbmeta_system':bytes(w.b)}; oldimg={'system':orig,'vbmeta_system':vbs}
# ---- remote signing of hashes: the release key never comes here ----
run_id=os.environ['GITHUB_RUN_ID']
def ask(n,hashes):
    open(f'req{n}.json','w').write(json.dumps([h.hex() for h in hashes])); print('waiting for signature',n,flush=True); open(f'ready{n}','w').write('1')
    end=time.time()+1500
    while time.time()<end:
        r=sp.run(['git','ls-remote','origin','refs/heads/claude/rom-sig'],stdout=sp.PIPE).stdout
        if r and sp.run(['git','fetch','-q','--depth','1','origin','claude/rom-sig']).returncode==0:
            s=sp.run(['git','show',f'FETCH_HEAD:sig-{run_id}-{n}.json'],stdout=sp.PIPE,stderr=sp.DEVNULL)
            if s.returncode==0: return [bytes.fromhex(x) for x in json.loads(s.stdout)]
        time.sleep(5)
    sys.exit('no signature came')
def good(h,sig):
    open('h','wb').write(h); open('s','wb').write(sig); return sp.run(['openssl','pkeyutl','-verify','-pubin','-inkey','pub.pem','-pkeyopt','digest:sha256','-in','h','-sigfile','s'],stdout=sp.DEVNULL,stderr=sp.DEVNULL).returncode==0
z=zipfile.ZipFile('rom.zip'); open('cert.pem','wb').write(z.read('META-INF/com/android/otacert')); open('pub.pem','wb').write(run('openssl','x509','-in','cert.pem','-pubkey','-noout')); print(run('openssl','x509','-in','cert.pem','-noout','-subject','-fingerprint','-sha256').decode())
# ---- payload ----
f=open('rom.zip','rb'); pi=z.getinfo('payload.bin')
def dataoff(i): f.seek(i.header_offset); h=f.read(30); a,b=struct.unpack('<HH',h[26:30]); return i.header_offset+30+a+b
base=dataoff(pi); f.seek(base); hdr=f.read(24); _,ver,ms,mss=struct.unpack('>4sQQI',hdr); mb=f.read(ms); msig=f.read(mss); blob=base+24+ms+mss; m=um.DeltaArchiveManifest(); m.ParseFromString(mb)
need(m.signatures_offset+m.signatures_size+24+ms+mss==pi.file_size,'payload layout'); f.seek(blob+m.signatures_offset); psig=f.read(m.signatures_size)
def sg(b):
    s=um.Signatures(); s.ParseFromString(b); need(len(s.signatures)==1,'one signature'); return s
def rest(h,src,n):
    while n: c=src.read(min(n,1<<24)); h.update(c); n-=len(c)
h=hashlib.sha256(hdr+mb); f.seek(blob); rest(h,f,m.signatures_offset)
need(good(sha(hdr+mb),sg(msig).signatures[0].data),'original metadata signature checks'); need(good(h.digest(),sg(psig).signatures[0].data),'original payload signature checks')
T=um.InstallOperation; bl=open('blobs.bin','wb'); off=0; changed=0
for p in m.partitions:
    n=p.partition_name
    if n in newimg:
        need(len(newimg[n])==p.new_partition_info.size and sha(oldimg[n])==p.new_partition_info.hash,n+' is the image in the payload'); p.new_partition_info.hash=sha(newimg[n])
        if p.HasField('estimate_cow_size') and n=='system': p.estimate_cow_size+=1<<20
    for o in p.operations:
        cut=lambda im:b''.join(im[x.start_block*4096:(x.start_block+x.num_blocks)*4096] for x in o.dst_extents)
        if n in newimg and cut(newimg[n])!=cut(oldimg[n]):
            need(o.type in(T.REPLACE,T.REPLACE_BZ,T.REPLACE_XZ),n+' changed part has data'); raw=cut(newimg[n]); changed+=1
            d={T.REPLACE:lambda:raw,T.REPLACE_BZ:lambda:bz2.compress(raw),T.REPLACE_XZ:lambda:lzma.compress(raw,check=lzma.CHECK_NONE,preset=6)}[o.type]()
            if len(d)>=len(raw): d=raw; o.type=T.REPLACE
            print('  ',n,'op',o.data_length,'->',len(d)); o.data_length=len(d); o.data_sha256_hash=sha(d)
        elif o.data_length: f.seek(blob+o.data_offset); d=f.read(o.data_length); need(True,'') if 0 else None
        else: continue
        assert sha(d)==o.data_sha256_hash; o.data_offset=off; off+=len(d); bl.write(d)
bl.close(); print('changed operations',changed,'data',m.signatures_offset,'->',off); m.signatures_offset=off; mb2=m.SerializeToString(); hdr2=struct.pack('>4sQQI',b'CrAU',ver,len(mb2),mss); mh=sha(hdr2+mb2); h=hashlib.sha256(hdr2+mb2)
with open('blobs.bin','rb') as b: rest(h,b,off)
ph=h.digest(); s1,s2=ask(1,[mh,ph]); need(good(mh,s1) and good(ph,s2),'new payload signatures match the same release certificate')
a=sg(msig); a.signatures[0].data=s1; b_=sg(psig); b_.signatures[0].data=s2; a=a.SerializeToString(); b_=b_.SerializeToString(); need(len(a)==mss and len(b_)==m.signatures_size,'signature sizes')
with open('payload.bin','wb') as o:
    o.write(hdr2+mb2+a)
    with open('blobs.bin','rb') as b: shutil.copyfileobj(b,o,1<<24)
    o.write(b_)
os.remove('blobs.bin'); psz=os.path.getsize('payload.bin'); h=hashlib.sha256(); crc=0
with open('payload.bin','rb') as o:
    while (c:=o.read(1<<24)): h.update(c); crc=zlib.crc32(c,crc)
e64=lambda x:base64.b64encode(x).decode()
pp=z.read('payload_properties.txt').decode(); val=dict(FILE_HASH=e64(h.digest()),FILE_SIZE=str(psz),METADATA_HASH=e64(mh),METADATA_SIZE=str(24+len(mb2)))
for k,x in val.items(): pp,c=re.subn(rf'(?m)^{k}=.*$',lambda _:f'{k}={x}',pp); need(c==1,k)
pp=pp.encode(); print(pp.decode())
# ---- zip: same entries, same order, same headers ----
infos=sorted(z.infolist(),key=lambda i:i.header_offset); ends=[i.header_offset for i in infos[1:]]+[z.start_dir]; new={'payload_properties.txt':pp}; size={i.filename:i.file_size for i in infos}; size['payload.bin']=psz; size['payload_properties.txt']=len(pp)
pos=0; loc={}
for i,e in zip(infos,ends):
    dh=dataoff(i)-i.header_offset; tail=e-dataoff(i)-i.compress_size
    if i.filename in('payload.bin','payload_properties.txt','META-INF/com/android/metadata','META-INF/com/android/metadata.pb'): need(i.compress_type==0 and not i.flag_bits&8 and tail==0,i.filename+' is plainly stored')
    loc[i.filename]=(pos,pos+dh); pos+=dh+(size[i.filename] if i.compress_type==0 else i.compress_size)+tail
md=z.read('META-INF/com/android/metadata'); mp=z.read('META-INF/com/android/metadata.pb')
def fix(line):
    def tok(x):
        k,o,n=x.split(b':'); n_=int(n); name=k.decode(); pad=len(n)
        if name=='payload_metadata.bin': r=(loc['payload.bin'][1],24+len(mb2)+mss)
        else:
            if name in('metadata','metadata.pb'): name='META-INF/com/android/'+name
            r=(loc[name][1],size[name])
        return b'%s:%d:%d'%(k,*r)
    s=line.rstrip(b' '); r=b','.join(tok(x) for x in s.split(b',')); need(len(r)<=len(line),'property files fit'); return r.ljust(len(line))
need(True,'rewriting offsets'); known={}
for l in md.split(b'\n'):
    if re.match(rb'ota-[a-z-]*property-files=',l):
        k,x=l.split(b'=',1)
        # the unchanged zip has to give exactly the offsets that are written in it
        for q in x.rstrip(b' ').split(b','):
            nm,o,n=q.split(b':'); nm=nm.decode(); nm='META-INF/com/android/'+nm if nm in('metadata','metadata.pb') else nm
            if nm=='payload_metadata.bin': need((int(o),int(n))==(base,24+ms+mss),'old offsets of '+nm)
            else: need((int(o),int(n))==(dataoff(z.getinfo(nm)),z.getinfo(nm).file_size),'old offsets of '+nm)
        known[x]=fix(x)
md2,mp2=md,mp
for x,y in known.items():
    need(md2.count(x)>=1,'found in metadata'); md2=md2.replace(x,y); xs=x if x in mp2 else x.rstrip(b' '); need(xs in mp2,'found in metadata.pb'); mp2=mp2.replace(xs,y if xs==x else y.rstrip(b' ').ljust(len(xs))); need(len(y.rstrip(b' '))<=len(xs),'pb length')
need(len(md2)==len(md) and len(mp2)==len(mp),'metadata sizes'); new['META-INF/com/android/metadata']=md2; new['META-INF/com/android/metadata.pb']=mp2
def zpatch(name,raw,at,csz=None): # crc, compressed size, size
    c,n=(crc,psz) if name=='payload.bin' else (zlib.crc32(new[name]),len(new[name])); return raw[:at]+struct.pack('<LLL',c,n,n)+raw[at+12:]
o=open(OUT,'wb')
for i,e in zip(infos,ends):
    f.seek(i.header_offset); dh=dataoff(i)-i.header_offset; f.seek(i.header_offset); lh=f.read(dh); assert o.tell()==loc[i.filename][0]
    if i.filename=='payload.bin':
        o.write(zpatch(i.filename,lh,14))
        with open('payload.bin','rb') as b: shutil.copyfileobj(b,o,1<<24)
    elif i.filename in new: o.write(zpatch(i.filename,lh,14)+new[i.filename])
    else: o.write(lh+f.read(e-i.header_offset-dh))
cd=o.tell(); f.seek(z.start_dir)
for _ in infos:
    c=f.read(46); need(c[:4]==b'PK\1\2','central entry'); a,b,k=struct.unpack('<HHH',c[28:34]); r=f.read(a+b+k); name=r[:a].decode(); need(b'\xff\xff\xff\xff' not in c[20:28]+c[42:46],'no zip64')
    if name=='payload.bin' or name in new: c=zpatch(name,c,16)
    o.write(c[:42]+struct.pack('<L',loc[name][0])+r)
eo=f.read(22); need(eo[:4]==b'PK\5\6','end record'); cs=o.tell()-cd; eo2=eo[:12]+struct.pack('<LL',cs,cd); o.write(eo2); o.close(); com=z.comment; need(len(com)==struct.unpack('<H',eo[20:22])[0],'comment')
# whole file signature: PKCS7 without signed attributes, over everything before the comment length
def fh(p,n):
    h=hashlib.sha256()
    with open(p,'rb') as x: rest(h,x,n)
    return h.digest()
cut=os.path.getsize('rom.zip')-len(com)-2; sigpos=None; oh=fh('rom.zip',cut)
for i in range(18,len(com)-256):
    if com[i:i+4]==b'\x04\x82\x01\x00' and good(oh,com[i+4:i+260]): sigpos=i+4
need(sigpos is not None,'original zip signature checks'); nh=fh(OUT,os.path.getsize(OUT)); s3,=ask(2,[nh]); need(good(nh,s3),'new zip signature matches the same release certificate')
with open(OUT,'ab') as o: o.write(struct.pack('<H',len(com))+com[:sigpos]+s3+com[sigpos+256:])
need(zipfile.ZipFile(OUT).testzip() is None,'zip CRCs'); print('DONE',OUT,os.path.getsize(OUT))
