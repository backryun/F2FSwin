# SPDX-License-Identifier: GPL-3.0-only
"""Generate the 4-KiB Linux 7.3.8 F2FS on-disk inventory from the pinned upstream archive."""
from pathlib import Path
import hashlib, re, subprocess, urllib.request
ROOT = Path(__file__).resolve().parents[1]
VERSION = '7.3.8'
ARCHIVE = f'linux-{VERSION}.tar.xz'
DIGEST = '92e118f37ec9971bb20f91144cc5907fac4af7899f60109681ce2462e0e22eec'
CACHE = ROOT / '.lab' / 'linux'
SRC = CACHE / f'linux-{VERSION}'
OUT = ROOT / 'docs' / f'linux-{VERSION}'
URL = 'https://cdn.kernel.org/pub/linux/kernel/v7.x/' + ARCHIVE
HEADER = 'include/linux/f2fs_fs.h'
RUNTIME = 'fs/f2fs/f2fs.h'
PATHS = ['fs/f2fs', HEADER, 'include/trace/events/f2fs.h', 'include/uapi/linux/f2fs.h',
         'Documentation/filesystems/f2fs.rst', 'Documentation/ABI/testing/sysfs-fs-f2fs', 'Makefile']

def prepare():
    CACHE.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)
    target = CACHE / ARCHIVE
    if not target.is_file():
        urllib.request.urlretrieve(URL, target)
    with target.open('rb') as stream:
        if hashlib.file_digest(stream, 'sha256').hexdigest() != DIGEST:
            raise ValueError('Wrong tarball digest')
    subprocess.run(['tar', '-xJf', str(target), '-C', str(CACHE),
                    *[f'linux-{VERSION}/{p}' for p in PATHS]], check=True)
    files = [p for folder in PATHS for p in ([SRC / folder] if (SRC / folder).is_file()
             else sorted((SRC / folder).rglob('*'))) if p.is_file()]
    with (OUT / 'sources.sha256').open('w', encoding='utf-8', newline='\n') as stream:
        for p in files:
            print(hashlib.sha256(p.read_bytes()).hexdigest(), ' ' + p.relative_to(SRC).as_posix(), file=stream)

def link(path, line):
    return f'[{path.split("/")[-1]} L{line}](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/{path}?h=v{VERSION}#n{line})'

def clean(path):
    return re.sub(r'/\*.*?\*/|//[^\n]*', lambda m: '\n' * m[0].count('\n'),
                  (SRC / path).read_text(encoding='utf-8'), flags=re.S)

# Constants below evaluate the header expressions for PAGE_SIZE=4096.
count = dict(MAX_PATH_LEN=64, MAX_VOLUME_NAME=512, F2FS_MAX_EXTENSION=64, F2FS_EXTENSION_LEN=8,
    VERSION_LEN=256, MAX_DEVICES=8, F2FS_MAX_QUOTAS=3, MAX_STOP_REASON=32, MAX_F2FS_ERRORS=16,
    MAX_ACTIVE_NODE_LOGS=8, MAX_ACTIVE_DATA_LOGS=8, MAX_ACTIVE_LOGS=16, F2FS_ORPHANS_PER_BLOCK=1020,
    F2FS_NAME_LEN=255, DEF_ADDRS_PER_INODE=923, DEF_NIDS_PER_INODE=5, DEF_ADDRS_PER_BLOCK=1018,
    NIDS_PER_BLOCK=1018, NAT_ENTRY_PER_BLOCK=455, SIT_VBLOCK_MAP_SIZE=64, SIT_ENTRY_PER_BLOCK=55,
    SIZE_OF_DENTRY_BITMAP=27, SIZE_OF_RESERVED=3, NR_DENTRY_IN_BLOCK=214, F2FS_SLOT_LEN=8,
    COMPRESS_DATA_RESERVED_SIZE=4)
width = {'__le16':2, '__le32':4, '__le64':8, '__u8':1, '__u32':4, 'char':1, 'u8':1, 'unsigned char':1}
desc = dict(
    f2fs_device='장치별 경로와 세그먼트 수. 여러 장치에 걸친 주소 변환에 사용.',
    f2fs_super_block='볼륨의 배치 기준. 블록 0과 1의 각 +1024에 복제된다. UUID, 기능, 영역 크기와 위치를 담는다.',
    f2fs_checkpoint='두 체크포인트 팩 중 일관된 최신 세대를 선택한다. 고정 헤더 뒤에 비트맵과 CRC가 온다.',
    f2fs_orphan_block='삭제됐지만 열린 채로 남은 inode의 복구 목록. 한 블록에 최대 1,020개.',
    f2fs_extent='논리 시작, 물리 시작, 연속 길이. inode 안의 빠른 경로이며 주소 트리로 대체 가능하다.',
    node_footer='노드 식별자와 소유자, 플래그, 체크포인트 세대와 다음 블록. 노드의 마지막 24바이트.',
    f2fs_inode='파일 메타데이터. 360부터 추가 속성과 주소가 겹치며 마지막 5개 NID는 직접 2개, 간접 2개, 이중 간접 1개다.',
    direct_node='데이터 블록 주소 1,018개. 예약 값은 일반 주소와 구분한다.',
    indirect_node='하위 노드를 가리키는 NID 1,018개. 주소를 얻으려면 NAT를 거친다.',
    f2fs_node='inode 또는 직접·간접 노드와 공통 푸터를 묶은 블록.',
    f2fs_nat_entry='NID가 속한 inode와 실제 노드 블록 위치, 재사용 구분용 버전.',
    f2fs_nat_block='NAT 항목 455개와 블록 끝 1바이트 여유. 테이블 세그먼트마다 복제본을 선택한다.',
    f2fs_sit_entry='세그먼트 종류와 유효 블록 수, 512비트 유효성 지도, 수정 시각.',
    f2fs_sit_block='SIT 항목 55개. 구조체 뒤 26바이트는 엔트리에 포함되지 않는다.',
    f2fs_summary='블록을 소유 노드로 역추적한다. 데이터 요약일 때 버전 및 노드 내 오프셋을 쓴다.',
    summary_footer='요약 블록 끝의 노드/데이터 구분과 체크섬 필드.',
    nat_journal_entry='NID와 갱신된 NAT 항목. 활성 NAT 페이지보다 먼저 조회한다.',
    nat_journal='가변 배열. 4 KiB 요약에서는 최대 38개이며 개수 필드는 바깥 저널에 있다.',
    sit_journal_entry='세그먼트 번호와 갱신된 SIT 항목.',
    sit_journal='가변 배열. 4 KiB 요약에서는 최대 6개이며 개수 필드는 바깥 저널에 있다.',
    f2fs_extra_info='누적 쓰기량 등을 위한 요약 내 추가 정보.',
    f2fs_journal='같은 위치가 NAT, SIT 또는 부가 정보로 해석된다. 4 KiB 요약에서는 실제 507바이트를 쓴다.',
    f2fs_summary_block='4 KiB일 때 7×512바이트 항목, 507바이트 저널, 5바이트 푸터. C 선언은 길이 0인 자리표시자다.',
    f2fs_dir_entry='파일명 해시, inode 번호, 이름 바이트 수와 유형. 이름 자체는 뒤의 별도 슬롯에 있다.',
    f2fs_dentry_block='27바이트 비트맵, 3바이트 간격, 214개 엔트리와 214개 이름 슬롯.',
    f2fs_xattr_header='인라인 및 외부 노드의 확장 속성 영역. magic은 0xF2F52011.',
    f2fs_xattr_entry='이름 뒤에 값이 이어진다. 전체 길이를 4바이트 단위로 올리며 0인 헤더가 끝을 나타낸다.',
    f2fs_acl_entry='사용자·그룹 ID가 필요한 POSIX ACL 항목.',
    f2fs_acl_entry_short='별도 ID가 없는 POSIX ACL 항목.',
    f2fs_acl_header='POSIX ACL 형식 버전 1.',
    compress_data='클러스터 압축 데이터의 길이와 선택적 체크섬. LZO, LZ4, Zstd, LZO-RLE를 구분한다.',
    fsverity_descriptor_location='verity 확장 속성에 기록한 설명자 주소. 해시 트리는 파일 크기를 64 KiB 경계로 올린 위치에서 시작한다.')
def records():
    for path in (HEADER, 'fs/f2fs/xattr.h', 'fs/f2fs/acl.h', RUNTIME, 'fs/f2fs/verity.c'):
        src = clean(path)
        for m in re.finditer(r'^struct\s+(\w+)\s*\{(.*?)^\}\s*(?:__packed)?;', src, re.M|re.S):
            key, body = m[1], m[2]
            if key not in desc and path != HEADER: continue
            fields = []
            # Frames have the current aggregate kind, starting offset and accumulated size.
            frame = [['struct',0,0]]
            for line in body.splitlines():
                line = line.strip()
                if not line: continue
                kind, start, size = frame[-1]
                at = start if kind == 'union' else start + size
                if line in ('union {', 'struct {'):
                    frame.append([line.split()[0], at, 0])
                    continue
                if line.startswith('}'):
                    _, _, used = frame.pop()
                    kind, _, size = frame[-1]
                else:
                    field = re.fullmatch(r'(struct\s+\w+|unsigned char|\w+)\s+(\w+)((?:\[\w*\])*)\s*;',line)
                    if not field: raise ValueError((key,line))
                    typ, name, dims = field.groups()
                    used = width[typ]
                    for dim in re.findall(r'\[(\w*)\]', dims):
                        used *= int(dim or 0) if not dim or dim.isdigit() else count[dim]
                    fields.append((at, used, name, typ + dims))
                frame[-1][2] = max(size,used) if kind == 'union' else size + used
            assert len(frame)==1
            width['struct '+key] = frame[0][2]
            yield key, path, src[:m.start()].count('\n')+1, frame[0][2], fields

def main():
    prepare()
    rows = list(records())
    assert len(rows) == len(desc) == 32 and {r[0] for r in rows} == set(desc)
    assert sum(r[1]==HEADER for r in rows)==25
    expected = dict(f2fs_super_block=3072, f2fs_inode=4072, f2fs_node=4096, f2fs_checkpoint=192,
                    f2fs_nat_entry=9, f2fs_sit_entry=74, f2fs_summary=7, f2fs_dentry_block=4096,
                    f2fs_xattr_header=24, compress_data=24, f2fs_orphan_block=4096)
    for k,s in expected.items(): assert width['struct '+k]==s, k
    lines = ['# Linux 7.3.8 F2FS 디스크 구조 및 필드', '',
             '[구현 현황으로 돌아가기](README.md)', '',
             f'기본 헤더의 구조체 25개와 확장 속성·ACL·압축·verity 구조체 7개, 총 {sum(len(r[4]) for r in rows)}개 필드 선언을 추출했다. 4 KiB 페이지에서 각 구조체의 시작을 0으로 둔다. 단위는 바이트다. 숫자는 리틀 엔디언이다. 같은 위치가 반복되면 union의 대안이다. 길이 0 또는 가변 배열은 고정 크기에 포함하지 않는다. 구조체의 고정 크기는 디스크 소비량과 다를 수 있다.',
             '', '| 번호 | 구조체 | 고정 크기 | 역할 | 원본 |','|---|---|---:|---|---|']
    for i,(key,path,line,size,fields) in enumerate(rows,1):
        lines.append(f'| D{i:02} | [{key}](#d{i:02}) | {size} | {desc[key]} | {link(path,line)} |')
    for i,(key,path,line,size,fields) in enumerate(rows,1):
        lines += ['',f'<a id="d{i:02}"></a>', f'## D{i:02} · {key}', '',desc[key], '',
                  '| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |','|---|---:|---:|---|']
        for at,n,name,typ in fields:
            lines.append(f'| `{name}` | {at} | {n or "가변/표식"} | `{typ}` |')
    lines += ['', '## 오류 및 체크포인트 중단 사유', '',
              '이 값은 진단용 인덱스다. 각 enum의 MAX 종결자는 제외했다. 비트 플래그와 구별한다.']
    src = clean(HEADER)
    for key in ['f2fs_error','stop_cp_reason']:
        body = re.search(r'enum '+key+r' {(.*?)};',src,re.S)[1]
        names=[n.strip() for n in body.split(',') if n.strip() and not n.strip().endswith('_MAX')]
        lines += ['',f'### {key}', '', '| 값 | 이름 |','|---:|---|'] + [f'| {i} | {n} |' for i,n in enumerate(names)]
    (OUT/'disk.md').write_text('\n'.join(lines)+'\n',encoding='utf-8',newline='\n')
    print('structures',len(rows),'fields',sum(len(r[4]) for r in rows))
if __name__ == '__main__': main()
