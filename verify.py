# Independent check of a ROM zip: unpack every partition with the hashes of the payload, compare with the old ROM
import zipfile,struct,hashlib,bz2,lzma,sys,os
import update_metadata_pb2 as um
from concurrent.futures import ProcessPoolExecutor as X
T=um.InstallOperation
def man(p):
    z=zipfile.ZipFile(p); i=z.getinfo('payload.bin'); f=open(p,'rb'); f.seek(i.header_offset); h=f.read(30); a,b=struct.unpack('<HH',h[26:30]); o=i.header_offset+30+a+b; f.seek(o); _,v,ms,s=struct.unpack('>4sQQI',f.read(24)); m=um.DeltaArchiveManifest(); m.ParseFromString(f.read(ms)); return m,o+24+ms+s
def one(a):
    p,n,d=a; m,b=man(p); q=[x for x in m.partitions if x.partition_name==n][0]; f=open(p,'rb'); o=open(f'{d}/{n}.img','w+b'); o.truncate(q.new_partition_info.size)
    for x in q.operations:
        f.seek(b+x.data_offset); y=f.read(x.data_length); assert hashlib.sha256(y).digest()==x.data_sha256_hash
        y={T.REPLACE:lambda:y,T.REPLACE_BZ:lambda:bz2.decompress(y),T.REPLACE_XZ:lambda:lzma.decompress(y)}[x.type](); k=0
        for e in x.dst_extents: o.seek(e.start_block*4096); o.write(y[k:k+e.num_blocks*4096]); k+=e.num_blocks*4096
        assert k==len(y)
    o.seek(0); h=hashlib.sha256()
    while (c:=o.read(1<<24)): h.update(c)
    assert h.digest()==q.new_partition_info.hash,n; return n,h.hexdigest()
if __name__=='__main__':
    m,_=man(sys.argv[1]); m0,_=man('rom.zip'); old={p.partition_name:p.new_partition_info.hash.hex() for p in m0.partitions}; off=0
    for p in m.partitions:
        for o in p.operations: assert o.data_offset==off; off+=o.data_length
    assert off==m.signatures_offset; print('data is in order'); os.makedirs('all',exist_ok=True)
    with X(4) as e:
        for n,h in e.map(one,[(sys.argv[1],p.partition_name,'all') for p in m.partitions]): print(n,'hash ok','same as v18' if old[n]==h else 'CHANGED')
