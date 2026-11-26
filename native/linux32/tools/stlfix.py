#!/usr/bin/env python3
"""Make the SGI STL headers (include/stl, from ee-gcc 2.96) build with modern g++: members inherited from a
dependent base need `this->`, and two out-of-line definitions need `typename`. Reads <file>.orig, writes <file>.
Run in include/stl."""
import re, sys
DATA={'_M_start','_M_finish','_M_end_of_storage','_M_map','_M_map_size','_M_node','_M_head','_M_header','_M_data_allocator','_M_node_allocator','_M_map_allocator'}
FN={'_M_allocate','_M_deallocate','_M_allocate_node','_M_deallocate_node','_M_allocate_map','_M_deallocate_map','_M_initialize_map','_M_create_nodes','_M_destroy_nodes','_M_get_node','_M_put_node','_M_bit_alloc','_M_create_node'}
names=DATA|FN
pat=re.compile(r'(?<![\w>.:~])(' + '|'.join(sorted(names,key=len,reverse=True)) + r')\b')
for f in sys.argv[1:]:
    L=open(f+'.orig').read().split('\n'); n=0
    for i,l in enumerate(L):
        st=l.strip()
        if st.startswith(('//','using','typedef','#','*','/*')): continue
        def rep(m):
            name=m.group(1); before=l[:m.start()]; after=l[m.end():]
            kw = re.search(r'\b(return|delete|throw)\s*$', before)
            if not kw and re.match(r'\s*;',after) and re.search(r'[\w*&>]\s*$',before): return name  # declaration
            if re.match(r'\s*;', after) and re.fullmatch(r'\s*', before) and name.endswith('_allocator'): return name
            if name in DATA and re.match(r'\s*\(',after) and not kw: return name  # mem-initializer
            if name in FN and re.match(r'\s*\(',after) and re.search(r'[\w*&>]\s+\**$',before) and not re.search(r'\b(return|=|delete|new)\s*$',before): return name
            if re.search(r'::\s*$',before): return name
            return 'this->'+name
        nl=pat.sub(rep,l)
        if nl!=l: n+=1; L[i]=nl
    t='\n'.join(L)
    t=re.sub(r'^list<_Tp,_Alloc>::iterator list<_Tp, _Alloc>::erase', 'typename list<_Tp,_Alloc>::iterator list<_Tp, _Alloc>::erase', t, flags=re.M)
    t=re.sub(r'^deque<_Tp,_Alloc,__bufsize>::iterator\s*$', 'typename deque<_Tp,_Alloc,__bufsize>::iterator ', t, flags=re.M)
    if f == 'stl_list.h':  # the friend operator==<> needs the template declared first
        t = t.replace('template <class _Tp, class _Alloc = __STL_DEFAULT_ALLOCATOR(_Tp) >\nclass list :',
            '#ifdef GT4_HOST\ntemplate <class _Tp, class _Alloc> class list;\n'
            'template <class _Tp, class _Alloc> inline bool operator==(const list<_Tp,_Alloc>&, const list<_Tp,_Alloc>&);\n#endif\n'
            'template <class _Tp, class _Alloc = __STL_DEFAULT_ALLOCATOR(_Tp) >\nclass list :', 1)
    open(f,'w').write(t); print(f,n)
