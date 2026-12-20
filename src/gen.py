import re,sys,os,ziglang
Z=os.path.dirname(ziglang.__file__)
names=set()
for sub in ('lib32','lib-common'):
    p=f'{Z}/lib/libc/mingw/{sub}/winspool.def'
    for l in open(p):
        l=l.split(';')[0].strip()
        if not l or l.startswith(('LIBRARY','EXPORTS')): continue
        n=l.split()[0].split('@')[0].split('=')[0].strip('"')
        if re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*',n): names.add(n)
extra='''GetPrinterDriver2A GetPrinterDriver2W GetCorePrinterDriversW CorePrinterDriverInstalledW GetPrinterDriverPackagePathW
InstallPrinterDriverFromPackageW UploadPrinterDriverPackageW DeletePrinterDriverPackageW ReportJobProcessingProgress
GetJobNamedPropertyValue SetJobNamedProperty DeleteJobNamedProperty EnumJobNamedProperties FreePrintPropertyValue FreePrintNamedPropertyArray
GetSpoolFileHandle CommitSpoolData CloseSpoolFileHandle OpenPrinter2A OpenPrinter2W AddPrinterConnection2A AddPrinterConnection2W
IsValidDevmodeA IsValidDevmodeW RegisterForPrintAsyncNotifications UnRegisterForPrintAsyncNotifications CreatePrintAsyncNotifyChannel
GetPrintExecutionData GetPrintOutputInfo PlayGdiScriptOnPrinterIC DocumentPropertySheets DevicePropertySheets
DevQueryPrint DevQueryPrintEx SpoolerDevQueryPrintW ExtDeviceMode AbortPrinter StartDocDlgA StartDocDlgW'''.split()
names|=set(extra)
names=sorted(names)
ORD=range(1,400)
with open('exports.S','w') as f:
    f.write('.intel_syntax noprefix\n.text\n')
    for i,n in enumerate(names):
        f.write(f'.globl _xp_{i}\n_xp_{i}: jmp dword ptr [_g_exp_tbl+{4*i}]\n')
    for j,o in enumerate(ORD):
        f.write(f'.globl _xo_{o}\n_xo_{o}: jmp dword ptr [_g_ord_tbl+{4*j}]\n')
with open('exports.c','w') as f:
    f.write('const char *const g_exp_names[]={\n'+''.join(f'"{n}",\n' for n in names)+'};\n')
    f.write(f'const int g_exp_count={len(names)};\nconst int g_ord_first={ORD[0]};\nconst int g_ord_count={len(ORD)};\n')
    f.write(f'void *g_exp_tbl[{len(names)}];\nvoid *g_ord_tbl[{len(ORD)}];\n')
with open('winspool.def','w') as f:
    f.write('LIBRARY "winspool.drv"\nEXPORTS\n')
    for i,n in enumerate(names): f.write(f'{n} = xp_{i} @{2000+i}\n')
    for o in ORD: f.write(f'xo_{o} @{o} NONAME\n')
print(len(names))
