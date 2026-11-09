import ctypes,fcntl,json,struct
lib=ctypes.CDLL('/usr/local/lib/libv3pcie.so.1',use_errno=True)
lib.fpga_open.argtypes=[ctypes.c_int];lib.fpga_open.restype=ctypes.c_void_p
lib.fpga_close.argtypes=[ctypes.c_void_p]
for name in ('fpga_bl_h2c_ch','fpga_bl_c2h_ch'):
 f=getattr(lib,name);f.argtypes=[ctypes.c_void_p,ctypes.c_int,ctypes.c_void_p,ctypes.c_int,ctypes.c_longlong];f.restype=ctypes.c_int
with open('/run/lock/iqtaxi-u230-0.lock','a') as lock:
 fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
 dev=lib.fpga_open(0)
 if not dev:raise OSError(ctypes.get_errno(),'open')
 try:
  for seq,opcode,target,address,nonce in [(1,1,0,0,0),(2,1,0,0,0xabcdef01),(3,3,1,4,0),(4,0,0,0,0),(5,1,0,0,0x1234)]:
   tx=(ctypes.c_uint32*8)(0x43333255,(opcode<<16)|(target<<8)|1,seq,address,nonce,0,0,0)
   rx=(ctypes.c_uint32*8)()
   sent=lib.fpga_bl_h2c_ch(dev,0,tx,8,5000)
   if sent!=8:
    raise OSError(ctypes.get_errno(), 'H2C diagnostic failed; C2H not submitted')
   received=lib.fpga_bl_c2h_ch(dev,0,rx,8,5000)
   print(json.dumps({'sent':sent,'received':received,'tx':[hex(x) for x in tx],'rx':[hex(x) for x in rx]}))
 finally:lib.fpga_close(dev)
