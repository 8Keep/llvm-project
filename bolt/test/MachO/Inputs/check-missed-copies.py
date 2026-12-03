#!/usr/bin/env python3
"""check-missed-copies.py <input image> <output image> <llvm-nm> <llvm-objdump>

For unwind-reuse-live-code.s: the functions that have a copy in the output
and whose original entry is not redirected. For each of them the row of the
unwind table that covers the original code has the encoding of the input, in
the input and in the output, and so has the row that covers the copy. The
test has no personality function and no LSDA."""
from pathlib import Path
import bisect,re,subprocess as S,sys

def read_image(path, tool):
    dump=S.check_output([tool,'--macho','--unwind-info',path],text=True)
    base_text=S.check_output([tool,'--macho','--private-headers',path],text=True)
    base=int(re.search(r'segname __TEXT\n\s*vmaddr (0x\w+)',base_text)[1],16)
    assert 'Number of personality functions in array:  0x0' in dump
    return (sorted((base+int(a,16),int(enc,16)) for a,enc in re.findall(r'function offset=(0x\w+), encoding(?:\[\d+\])?=(0x\w+)',dump)),base)

def check(old, new, syms, count=7):
    def encoding(rows,pc):
        i=bisect.bisect_right(rows,(pc,1<<32))-1
        assert i>=0,(pc,'before first row')
        return rows[i][1]
    missed=[(name,p,c) for name,p,c,redirected in syms if not redirected]
    assert len(missed)==count,(len(missed),count)
    for name,address,copy in missed:
        want=encoding(old,address)
        assert want!=0 and encoding(new,address)==want and encoding(new,copy)==want,name
    return missed

if __name__=='__main__':
    inp,out,nm,obj=sys.argv[1:5]; import struct
    def addresses(file):
        sy=S.check_output([nm,'-nm',file],text=True)
        return {(seg,name):int(va,16) for va,seg,name in re.findall(r'^([0-9a-f]+) \((__[^,]+),[^)]+\).* (\S+)$',sy,re.M)}
    def firstword(file,addr):
        data=Path(file).read_bytes();pos=32
        for _ in range(struct.unpack_from('<I',data,16)[0]):
            kind,n=struct.unpack_from('<II',data,pos)
            if kind==25:
                va,vs,off,fs=struct.unpack_from('<QQQQ',data,pos+24)
                if va<=addr and addr+4<=va+fs:return struct.unpack_from('<I',data,off+addr-va)[0]
            pos+=n
        raise ValueError(hex(addr))
    old,_=read_image(inp,obj);new,_=read_image(out,obj);orig=addresses(inp);copied=addresses(out)
    syms=[(name,orig['__TEXT',name],addr,firstword(inp,orig['__TEXT',name])!=firstword(out,orig['__TEXT',name])) for (seg,name),addr in copied.items() if seg=='__BOLT' and ('__TEXT',name) in orig]
    for name,pc,copy in check(old,new,syms): print(name,hex(pc),hex(copy))
