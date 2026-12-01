"""Run the known unpacker in a CPU emulator with synthetic imports."""
from pathlib import Path
import hashlib
import sys
import pefile,struct
from unicorn import *
from unicorn.x86_const import *
f=Path(sys.argv[1])
if hashlib.sha256(f.read_bytes()).hexdigest() != '68c4e25853afe2664abafc4a766de393c0b058c71c1faf37bdcfc4df766ab2e6':
 raise SystemExit('Unsupported input executable SHA-256')
p=pefile.PE(str(f))
u=Uc(UC_ARCH_X86,UC_MODE_32)
base=p.OPTIONAL_HEADER.ImageBase
u.mem_map(base,p.OPTIONAL_HEADER.SizeOfImage)
u.mem_write(base,bytes(p.__data__[:0x200]))
for s in p.sections:
 if s.SizeOfRawData: u.mem_write(base+s.VirtualAddress,s.get_data())
u.mem_map(0x70000000,0x100000)
u.reg_write(UC_X86_REG_ESP,0x700ff000)
def put(a,n):u.mem_write(a,struct.pack('<I',n))
def get(a):return struct.unpack('<I',u.mem_read(a,4))[0]
def cstr(a):return bytes(u.mem_read(a,256)).split(b'\0')[0]
def ret(n,v):
 esp=u.reg_read(UC_X86_REG_ESP)
 u.reg_write(UC_X86_REG_EAX,v)
 u.reg_write(UC_X86_REG_ESP,esp+4+4*n)
 u.reg_write(UC_X86_REG_EIP,get(esp))
imports={}
for d in p.DIRECTORY_ENTRY_IMPORT:
 for i in d.imports:
  addr=0x70001000+len(imports)*16
  imports[addr]=i.name
  put(i.address,addr)
resolved={}
dlls={}
def hook(u,a,n,_):
 esp=u.reg_read(UC_X86_REG_ESP)
 if a in imports:
  x=get(esp+4)
  if imports[a]==b'LoadLibraryA':
   dll=cstr(x)
   h=0x71000000+len(dlls)*0x10000
   dlls[h]=dll
   print('DLL',dll,flush=True)
   ret(1,h)
  else:
   x2=get(esp+8)
   sym=x2 if x2<65536 else cstr(x2)
   key=(dlls.get(x,x),sym)
   addr=resolved.setdefault(key,0x70100000+len(resolved)*16)
   ret(2,addr)
 elif 0x401000<=a<0x3351000:
  print('unpacked transfer',hex(a), 'resolved',len(resolved))
  u.emu_stop()
u.hook_add(UC_HOOK_CODE,hook,begin=0x401000,end=0x3350fff)
u.hook_add(UC_HOOK_CODE,hook,begin=0x70001000,end=0x70001100)
try:u.emu_start(base+0x154,0,count=800_000_000,timeout=50_000_000)
except UcError as e:print(e)
print('EIP',hex(u.reg_read(UC_X86_REG_EIP)),'resolved',len(resolved))
if u.reg_read(UC_X86_REG_EIP) != 0xa08500 or len(resolved) != 244:
 raise SystemExit('The unpacker did not reach the expected handoff')
out=Path(__file__).resolve().parent/'work'
out.mkdir(exist_ok=True)
(out/'unpacked-mapped.bin').write_bytes(u.mem_read(base,0x2f51000))
(out/'resolved-imports.txt').write_text('\n'.join(f'{v:x} {k}' for k,v in resolved.items()))
