"""Package Cargo dependency attributions from already-cached metadata and license files."""
import argparse,json,os,shutil,subprocess
from pathlib import Path
root=Path(__file__).resolve().parents[1]
args=argparse.ArgumentParser();args.add_argument('--output',required=True);args.add_argument('--target',default='x86_64-pc-windows-msvc');opts=args.parse_args()
env=dict(os.environ)
env.setdefault('CARGO_HOME',str(root/'.cache/cargo'))
cargo=shutil.which('cargo',path=env.get('PATH'))
if cargo is None:
 candidate=root/'.cache/rust-overnight/toolchain/bin/cargo.exe'
 if candidate.is_file():cargo=str(candidate)
if cargo is None:raise SystemExit('Cargo was not found on PATH or in the repository Rust toolchain cache')
result=subprocess.run([str(cargo),'metadata','--locked','--offline','--format-version','1','--filter-platform',opts.target],cwd=root/'apps/windows-rust',env=env,check=True,capture_output=True,text=True)
metadata=json.loads(result.stdout);sections=[(root/'apps/windows-rust/NOTICE').read_text(encoding='utf-8'),(root/'apps/windows-rust/licenses/LicenseRef-Slint-Royalty-free-2.0.md').read_text(encoding='utf-8')]
inventory=[]
for package in sorted(metadata['packages'],key=lambda p:(p['name'],p['version'])):
 if package['name']=='rdpplus':continue
 directory=Path(package['manifest_path']).parent
 sections.append(f"\n{'='*70}\n{package['name']} {package['version']}\nLicense: {package['license']}\nRepository: {package['repository']}\n")
 candidates={*directory.glob('LICENSE*'),*directory.glob('COPYING*'),*directory.glob('NOTICE*')}
 if package['license_file']:candidates.add(directory/package['license_file'])
 files=sorted({file for candidate in candidates for file in (candidate.rglob('*')if candidate.is_dir()else[candidate])if file.is_file()})
 supplied=root/'.cache/license-texts'/(package['name']+'-'+package['version'])
 if not files and supplied.is_dir():files=sorted(file for file in supplied.iterdir()if file.is_file()and file.name!='sources.json')
 inventory.append({'package':package['name'],'version':package['version'],'license':package['license'],'files':[str(file.relative_to(root/'.cache'))if file.is_relative_to(root/'.cache')else str(file.relative_to(directory))for file in files]})
 for file in files:
  if file.is_file():sections.append(file.name+'\n'+file.read_text(encoding='utf-8',errors='replace'))
Path(opts.output).write_text('\n'.join(sections),encoding='utf-8')
Path(opts.output).with_suffix('.inventory.json').write_text(json.dumps(inventory,ensure_ascii=False,indent=2),encoding='utf-8')
print(f"Rust notices: {len(metadata['packages'])-1} dependency packages")
