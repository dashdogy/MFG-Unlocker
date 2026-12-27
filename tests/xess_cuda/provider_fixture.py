import argparse, hashlib, os, pathlib, shutil, subprocess
p=argparse.ArgumentParser();p.add_argument('--exe',required=True);p.add_argument('--dll',required=True);p.add_argument('--host',required=True);p.add_argument('--runtime',required=True);p.add_argument('--output',required=True);a=p.parse_args()
runtime=pathlib.Path(a.runtime)
assert hashlib.sha256((runtime/'libxess_fg.dll').read_bytes()).hexdigest()=='ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27'
outputs=[]
# xefgcopy.1: under the OptiScaler stand-in the provider runs on its own copy of XeFG, kept in LOCALAPPDATA (each mode's own
# folder here). shared: that folder cannot be made, so it runs on the stand-in's image, as before; same frames.
for mode in ('off','on','shared'):
    folder=pathlib.Path(a.output)/mode;folder.mkdir(parents=True,exist_ok=True)
    dll=folder/'MFGUnlocker.dll';host=folder/'OptiScaler.dll';exe=folder/pathlib.Path(a.exe).name
    shutil.copy2(a.dll,dll);shutil.copy2(a.host,host);shutil.copy2(a.exe,exe)
    for name in ('libxess_fg.dll','libxell.dll'):shutil.copy2(runtime/name,folder/name)
    # Product logs follow the executable directory, so each mode needs its own executable copy.
    local=folder.resolve()/'local'
    if mode=='shared':local.write_text('a file, not a folder')
    else:local.mkdir(exist_ok=True)
    result=subprocess.run([str(exe.resolve()),str(dll.resolve()),str(host.resolve()),str(folder.resolve()),'off' if mode=='off' else 'on'],cwd=folder,env={**os.environ,'LOCALAPPDATA':str(local)},stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=180)
    (folder/'fixture.log').write_text(result.stdout,encoding='utf-8');print(result.stdout)
    assert result.returncode==0,f'{mode} provider fixture failed: {result.returncode}'
    outputs.append((folder/'frame-hashes.txt').read_bytes())
    # V1.8 (mfgfolder.1): the product's log is in MFG-Unlocker beside the executable; the fixture's own beside it.
    logs='\n'.join(path.read_text(encoding='utf-8-sig',errors='replace')
        for path in [*folder.glob('*.log'),*(folder/'MFG-Unlocker').glob('*.log')])
    assert 'provider_prepare' in logs and '"ported":true' in logs,'real ported provider preparation was not logged'
    own='"own":true' in logs and '"image":"own"' in logs
    assert own==(mode!='shared'),f'{mode}: the provider ran on the wrong XeFG image'
    copies=list(local.glob('RTXMFG/XeFG/*/*')) if local.is_dir() else []
    if own:
        assert [c.name for c in copies]==['rtxmfg_xefg.dll'] and copies[0].read_bytes()==(runtime/'libxess_fg.dll').read_bytes(),'the copy is not the runtime'
        assert '"stage":"host_unlock"' not in logs,'the shared image was patched for the provider'
    else:assert '"own":false,"reason":"folder"' in logs and '"stage":"host_unlock"' in logs,'the shared image was not used as before'
    # provkey.1: the alternating-inputs feature kept its XeFG context while a slot's input copy followed the game.
    assert 'd3d12_provider_inputs' in logs and '"context_kept":true' in logs,'an input format change did not keep the XeFG context'
assert outputs[0]==outputs[1],'on/off generated output hashes differ'
assert outputs[1]==outputs[2],"the own copy's frames differ from the shared image's"
print('D3D12_PROVIDER_ON_OFF_EQUIVALENCE_PASS outputs',len(outputs[0].splitlines()))
