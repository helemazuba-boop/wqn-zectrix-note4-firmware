#!/usr/bin/env python3
"""Ordinary full-store descriptor read/GC preservation; actual POSIX/SDK CRC, NOT HIL."""
import argparse,tempfile
from pathlib import Path
import test_word_local_descriptor as driver
from test_outbox_forensics import function
ROOT=Path(__file__).resolve().parents[1]
MUTATIONS={
 'io-fallback':('ReadLocalDescriptorFamily','if (primary != ESP_ERR_NOT_FOUND && primary != ESP_ERR_INVALID_SIZE &&\n        primary != ESP_ERR_INVALID_CRC) return primary;','/* wrong: every failed primary authorizes backup */'),
 'unknown-header-backup':('ReadCanonicalLocalFamily','if (result == ESP_ERR_NOT_FOUND) result =','if (result != ESP_OK) result ='),
 'format-as-corrupt':('ParseLocalDescriptorHeader','return ESP_ERR_INVALID_STATE;','return ESP_ERR_INVALID_CRC;'),
 'payload-as-corrupt':('DecodeLocalDescriptor','if (!DecodeSession(payload, &session)) return ESP_ERR_INVALID_STATE;','if (!DecodeSession(payload, &session)) return ESP_ERR_INVALID_CRC;'),
 'oversize-as-corrupt':('ReadLocalDescriptorFile','return ESP_ERR_NOT_SUPPORTED;','return ESP_ERR_INVALID_SIZE;'),
 'ignore-eof':('ReadLocalDescriptorFile','if (io_error || !at_eof || !closed)','(void)at_eof; if (io_error || !closed)'),
 'ignore-active-token':('PruneLocalDescriptorsImpl','LocalDescriptorSameFamily(id,active_session_id)','id == active_session_id'),
 'ignore-outbox-token':('LocalDescriptorHasOutboxReference','return LocalDescriptorSameFamily(id,session_id);','return id==session_id;'),
 'ignore-slot-token':('LocalDescriptorIsResumableSlot','LocalDescriptorSameFamily(parsed.remote.session_id,session_id)','parsed.remote.session_id==session_id'),
}
def transform(text,mutation):
 if not mutation:return text
 name,old,new=MUTATIONS[mutation]
 marker='esp_err_t '+name+'('
 if name=='PruneLocalDescriptorsImpl':marker+='const std::string& active_session_id)\n{'
 body=function(text,marker)
 # Header format has a second STATE return for UUID width; change only its
 # explicitly delimited format branch, not a broad accidental replacement.
 count=body.count(old)
 if mutation=='format-as-corrupt':
  if count!=2:raise RuntimeError('header mutation boundary drift')
  body_new=body.replace(old,new,1)
 else:
  if count!=1:raise RuntimeError('family mutation boundary drift')
  body_new=body.replace(old,new)
 if text.count(body)!=1:raise RuntimeError('family function extraction drift')
 return text.replace(body,body_new,1)

def fixture():
 s=(ROOT/'scripts/testdata/word_local_descriptor.cpp').read_text()
 s=s.replace('bool g_fail_fopen = false;','bool g_fail_fopen = false;\nstd::string g_family_path,g_family_fault;\nstd::map<FILE*,std::string> g_family_streams;')
 old='''    if (g_fail_fopen) { errno = EIO; return nullptr; }
    const std::string p = Redirect(path);
    return __real_fopen(p.c_str(), mode);'''
 new='''    if (g_fail_fopen || (g_family_path==path && g_family_fault=="open")) { errno = EIO; return nullptr; }
    const std::string p = Redirect(path);
    FILE* file=__real_fopen(p.c_str(),mode);if(file)g_family_streams[file]=path;return file;'''
 if s.count(old)!=1:raise RuntimeError('family VFS seam drift')
 s=s.replace(old,new)
 marker='int main('
 if s.count(marker)!=1:raise RuntimeError('family main boundary drift')
 at=s.index(marker);s=s[:at]+(ROOT/'scripts/testdata/descriptor_family_preservation.cpp').read_text()+'\n'+s[at:]
 anchor='    std::printf("%d PASS / %d FAIL (real descriptor codec/files/seam; NOT HIL)\\n",'
 if s.count(anchor)!=1:raise RuntimeError('family completion boundary drift')
 return s.replace(anchor,'    FamilyCases();\n'+anchor)

def main():
 p=argparse.ArgumentParser(description=__doc__);g=p.add_mutually_exclusive_group();g.add_argument('--source',type=Path);g.add_argument('--mutation',choices=MUTATIONS);a=p.parse_args()
 source=a.source or ROOT/'main/word_study_store.cpp';text=transform(source.read_text(),a.mutation)
 with tempfile.TemporaryDirectory(prefix='wqn-family-policy-') as tmp:
  path=Path(tmp)/'word_study_store.cpp';path.write_text(text)
  # Full production Word store/session units and actual SDK CRC; owner, NVS,
  # timer, file faults and StorageService scheduling remain explicit ports.
  code=driver.main(fixture_source=fixture(),source=path,extra_wraps=('fread','__fread_chk','ferror','fclose'),real_crc=True,sanitizers=True)
  print('Descriptor family preservation complete; full production store/real POSIX/SDK CRC; NOT HIL',flush=True)
  return code
if __name__=='__main__':raise SystemExit(main())
