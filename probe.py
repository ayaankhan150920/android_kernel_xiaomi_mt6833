import zipfile,struct,hashlib,bz2,lzma,sys,os
import update_metadata_pb2 as um
z=zipfile.ZipFile('rom.zip')
for i in z.infolist(): print(i.filename,i.compress_type,i.file_size,i.header_offset,i.extra.hex()[:40],i.date_time)
print('comment',len(z.comment)); open('comment.bin','wb').write(z.comment)
pi=z.getinfo('payload.bin'); f=open('rom.zip','rb'); f.seek(pi.header_offset); h=f.read(30); n,e=struct.unpack('<HH',h[26:30]); base=pi.header_offset+30+n+e; assert pi.compress_type==0
f.seek(base); magic,ver,ms,sigs=struct.unpack('>4sQQI',f.read(24)); mb=f.read(ms); m=um.DeltaArchiveManifest(); m.ParseFromString(mb); print(magic,ver,ms,sigs,'roundtrip',m.SerializeToString()==mb)
blob=base+24+ms+sigs; print('sig off',m.signatures_offset,m.signatures_size,'minor',m.minor_version,'ts',m.max_timestamp,'block',m.block_size,'partial',m.partial_update)
print(m.dynamic_partition_metadata)
T=um.InstallOperation.Type
for p in m.partitions:
    c={}
    for o in p.operations: c[T.Name(o.type)]=c.get(T.Name(o.type),0)+1
    print(p.partition_name,p.new_partition_info.size,p.new_partition_info.hash.hex(),c,'cow',p.estimate_cow_size,p.estimate_op_count_max,'fields',[d.name for d,_ in p.ListFields()])
    if p.partition_name in('system','vbmeta_system'):
        out=open(p.partition_name+'.img','wb'); out.truncate(p.new_partition_info.size)
        for o in p.operations:
            d=b''
            if o.data_length: f.seek(blob+o.data_offset); d=f.read(o.data_length); assert hashlib.sha256(d).digest()==o.data_sha256_hash
            if o.type==T.Value('REPLACE_BZ'): d=bz2.decompress(d)
            elif o.type==T.Value('REPLACE_XZ'): d=lzma.decompress(d)
            elif o.type!=T.Value('REPLACE'): assert T.Name(o.type) in('ZERO','DISCARD'),o; continue
            k=0
            for x in o.dst_extents: out.seek(x.start_block*4096); out.write(d[k:k+x.num_blocks*4096]); k+=x.num_blocks*4096
        out.close(); assert hashlib.sha256(open(p.partition_name+'.img','rb').read()).digest()==p.new_partition_info.hash; print('  extracted ok')
for n in('payload_properties.txt','META-INF/com/android/metadata'): print(n,'\n',z.read(n).decode())
d=open('system.img','rb').read(); k=-1
while 1:
    k=d.find(b'lunaris.maintainer=',k+1)
    if k<0: break
    print('maintainer at',k,d[k-3:k+40])
k=-1; n=0
while 1:
    k=d.find(b'Anas Vhora',k+1)
    if k<0: break
    n+=1; print('name at',k,d[max(0,k-40):k+30])
