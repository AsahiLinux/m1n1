from m1n1.trace import Tracer
from m1n1.trace.dart import DARTTracer
from m1n1.trace.asc import ASCTracer, EP, EPState, msg, msg_log, DIR, EPContainer
from m1n1.utils import *
from m1n1.constructutils import *
from m1n1.proxyutils import RegMonitor

from construct import *
import sys
import struct

iomon = RegMonitor(hv.u, ascii=True)
iomon_args = RegMonitor(hv.u, ascii=True)

class PMPMessage(Register64):
    TYPE = 56, 48

class PMPMessage_IOVATableAck(PMPMessage):
    TYPE = 56, 48, Constant(0x11)
    IOVA = 47, 0

class PMPMessage_Malloc(PMPMessage):
    TYPE = 56, 48, Constant(0x12)
    SIZE = 23, 0

class PMPMessage_MallocAck(PMPMessage):
    TYPE = 56, 48, Constant(0x13)
    IOVA = 47, 0

class PMPMessage_Free(PMPMessage):
    TYPE = 56, 48, Constant(0x14)
    IOVA = 47, 0

class PMPMessage_SetBuf(PMPMessage):
    TYPE = 56, 48, Constant(0x30)
    IOVA = 47, 0

class PMPMessage_Advertise(PMPMessage):
    TYPE = 56, 48, Constant(0x32)
    IOVA = 47, 0

class PMPMessage_AdvertiseAck(PMPMessage):
    TYPE = 56, 48, Constant(0x33)
    INDEX = 47, 32
    SIZE = 31, 0

class PMPMessage_SetVal(PMPMessage):
    TYPE = 56, 48, Constant(0x34)
    INDEX = 15, 0

class PMPMessage_SetValAck(PMPMessage):
    TYPE = 56, 48, Constant(0x35)
    SIZE = 31, 0

class PMPEp(EP):
    BASE_MESSAGE = PMPMessage

    GetIOVATable = msg_log(0x10, DIR.RX)

    @msg(0x11, DIR.TX, PMPMessage_IOVATableAck)
    def GetIOVATableAck(self, msg):
        ptr = msg.IOVA
        if not ptr:
            return
        lines = []
        self.tracer.dart.invalidate_cache()
        while 1:
            host, periph, size = struct.unpack("<QQQ", self.tracer.ioread(ptr, 24))
            if host == 0:
                break
            ptr += 24
            lines.append(f'Host: {host:x}, Peripheral: {periph:x}, Size: {size:x}')
        self.log('IO Mapping table:\n' + '\n'.join(lines))

    Malloc = msg_log(0x12, DIR.RX, PMPMessage_Malloc)
    MallocAck = msg_log(0x13, DIR.TX, PMPMessage_MallocAck)
    Free = msg_log(0x14, DIR.RX, PMPMessage_Free)
    FreeAck = msg_log(0x15, DIR.TX)

    @msg(0x30, DIR.RX, PMPMessage_SetBuf)
    def SetBuf(self, msg):
        self.log(f'SetBuf: {msg}')
        self.tracer.dart.invalidate_cache()
        self.buf_ptr, _ = struct.unpack("<QQ", self.tracer.ioread(msg.IOVA, 16))
        iomon.add(self.buf_ptr, 4096)

    SetBufAck = msg_log(0x31, DIR.TX, PMPMessage)

    @msg(0x32, DIR.RX, PMPMessage_Advertise)
    def Advertise(self, msg):
        self.tracer.dart.invalidate_cache()
        self.log("Descriptor:")
        data = self.tracer.ioread(msg.IOVA, 0x50)
        chexdump(data, print_fn=self.log)
        self.adv_size = struct.unpack("<I", data[0x40:0x44])[0]

    @msg(0x33, DIR.TX, PMPMessage_AdvertiseAck)
    def AdvertiseAck(self, msg):
        if self.adv_size == 0:
            iomon.poll()



    @msg(0x34, DIR.RX, PMPMessage_SetVal)
    def SetVal(self, msg):
        chexdump(self.tracer.ioread(self.buf_ptr, 0x50), print_fn=self.log)

    SetValAck = msg_log(0x35, DIR.TX, PMPMessage_SetValAck)

class PMPTracer(ASCTracer):
    ENDPOINTS = {0x20: PMPEp}

    def w_CPU_CONTROL(self, val):
        iomon_args.poll()
        super().w_CPU_CONTROL(val)

dart_pmp_tracer = DARTTracer(hv, "/arm-io/dart-pmp", verbose=4)
dart_pmp_tracer.start()

pmp_tracer = PMPTracer(hv, "/arm-io/pmp", verbose=1)
pmp_tracer.start(dart_pmp_tracer.dart)

def readmem_iova(addr, size, readfn=None):
    try:
        return dart_pmp_tracer.dart.ioread(0, addr, size)
    except Exception as e:
        print(e)
        return None

iomon.readmem = readmem_iova
def readmem_phys(addr, size, readfn=None):
    return hv.iface.readmem(addr, size)
iomon_args.readmem = readmem_phys
#iomon_args.add(*u.adt["/arm-io/pmp"].get_reg(2))
#iomon_args.poll()

class R_PmpStatus(Register64):
    READY = 0

pmp_bits = {dev.name:(dev.id1 - 1) for dev in u.adt['/arm-io/pmgr'].devices if dev.id1 != 0}
print(pmp_bits)

R_StatusMap = type('R_StatusMap', (Register64,), pmp_bits)

pmp_nub = u.adt['/arm-io/pmp/iop-pmp-nub']
soc_dev = pmp_nub.soc_device
regs = {}
for p in pmp_nub.ptd_range:
    match p.name:
        case 'SOC-DEV-PS-REQ': t = R_StatusMap
        case 'PMP-STATUS': t = R_PmpStatus
        case _: t = Register64

    match p.name:
        case 'SOC-DEV-DVFS': nmap = [d.name for d in soc_dev if d.dvfs]
        case 'SOC-DEV-BWR': nmap = [d.name for d in soc_dev if d.bw_req]
        case _: nmap = None

    for i in range(p.count):
        if nmap:
            subname = nmap[i] if i < len(nmap) else f"_{i}_UNK"
        else:
            subname = str(i)

        # 128-bit register?
        rd_off = p.offset * 16 + i * 16
        regs[f'{p.name}.{subname}.0.RD'] = rd_off, t
        regs[f'{p.name}.{subname}.1.RD'] = rd_off + 8, t

        regs[f'{p.name}.{subname}.WR'] = 0x10000 + p.offset * 8 + i * 8, t

PMPRegs = type("PMPRegs", (RegMap,), regs)

if u.adt['/arm-io'].compatible[0].startswith(('arm-io,t600', 'arm-io,t602')):
    pmp_base = 0x28e3c0000
    pmp_len = 0x20000
elif u.adt['/arm-io'].compatible[0].startswith('arm-io,t8112'):
    pmp_base = 0x23b3c0000
    pmp_len = 0x20000
elif u.adt['/arm-io'].compatible[0].startswith('arm-io,t8122'):
    # untested
    pmp_base = 0x2d03c0000
    pmp_len = 0x20000
elif u.adt['/arm-io'].compatible[0].startswith('arm-io,t6030'):
    # untested
    pmp_base = 0x3503c0000
    pmp_len = 0x24000
elif u.adt['/arm-io'].compatible[0].startswith(('arm-io,t6031', 'arm-io,t6034')):
    pmp_base = 0x2903c0000
    pmp_len = 0x30000
else:
    print("FIXME: put the correct pmgr PMS_PTS_PTD reg for your machine here")
    exit(1)


class PMPRegTracer(Tracer):

    def start(self):
        #self.trace(start, len, TraceMode.HOOK)
        self.trace_regmap(pmp_base, pmp_len, PMPRegs, name="PMP", regmap_offset=0, mode=TraceMode.ASYNC)
    def hook_w(self, addr, val, width, **kwargs):
        self.hv.log(f"PMP: W {addr:#x} <- {val:#x}")
        super().hook_w(addr, val, width, **kwargs)
    def hook_r(self, addr, width, **kwargs):
        val = super().hook_r(addr, width, **kwargs)
        self.hv.log(f"PMP: R {addr:#x} = {val:#x}")
        return val
    def evt_rw(self, *args, **kwargs):
        super().evt_rw(*args, **kwargs)


rt = PMPRegTracer(hv)
rt.verbose = 4
rt.start()
