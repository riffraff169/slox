if exists("b:did_ftplugin")
    finish
endif
let b:did_ftplugin = 1

setlocal shiftwidth=2
setlocal tabstop=2
setlocal softtabstop=2
setlocal expandtab

setlocal cindent

let b:undo_ftplugin = "setlocal shiftwidth< tabstop< softtabstop< expandtab< cindent< omnifunc<"
let b:undo_ftplugin .= "|silent! nunmap <buffer> gd|silent! nunmap <buffer> K"
let b:undo_ftplugin .= "|silent! nunmap <buffer> gr|silent! nunmap <buffer> <leader>n"
let b:undo_ftplugin .= "|silent! nunmap <buffer> <leader>s|silent! nunmap <buffer> <leader>w"

let s:ftplugin_dir = expand('<sfile>:p:h')

" Set omnifunc only when vim-lsp is available.
if exists("g:lsp_loaded")
    setlocal omnifunc=lsp#complete
endif

function! s:find_slox_lsp() abort
    if !empty($SLOX_LSP) && filereadable($SLOX_LSP)
        return $SLOX_LSP
    endif

    let l:candidates = []

    if !empty($SLOX_LIB)
        call add(l:candidates, $SLOX_LIB . '/lsp.lox')
    endif

    " Support running directly from a source checkout where extras/ is on
    " the Vim runtimepath.
    call add(l:candidates, s:ftplugin_dir . '/../lib/lsp.lox')

    let l:exe = exepath('slox')
    if !empty(l:exe)
        let l:prefix = fnamemodify(l:exe, ':h:h')
        call extend(l:candidates, [
                    \ l:prefix . '/lib64/slox/lib/lsp.lox',
                    \ l:prefix . '/lib/slox/lib/lsp.lox',
                    \ l:prefix . '/lib/slox/lsp/lsp.lox',
                    \ l:prefix . '/lib/lsp.lox',
                    \ ])
    endif

    for l:path in l:candidates
        if filereadable(l:path)
            return simplify(l:path)
        endif
    endfor

    return ''
endfunction

" Register the slox language server once, if vim-lsp and slox are available.
if executable('slox') && exists("g:lsp_loaded") && !exists("g:slox_lsp_registered")
    let s:lsp_path = s:find_slox_lsp()

    if !empty(s:lsp_path)
        let g:slox_lsp_registered = 1
        let g:slox_lsp_command = [
                    \ 'slox',
                    \ '-I', fnamemodify(s:lsp_path, ':h'),
                    \ s:lsp_path,
                    \ ]

        augroup SloxLspSetup
            autocmd!
            autocmd User lsp_setup call lsp#register_server({
                        \ 'name': 'slox-lsp',
                        \ 'cmd': g:slox_lsp_command,
                        \ 'allowlist': ['lox'],
                        \ })
        augroup END

        " Also attach when lsp_setup already ran before this file type loaded.
        silent! call lsp#enable()
        silent! call lsp#activate()
    endif
endif

" Configure keybindings when an LSP buffer attaches.
function! s:on_lsp_buffer_init() abort
    if &filetype !=# 'lox'
        return
    endif

    nnoremap <buffer> <silent> gd :LspDefinition<CR>
    nnoremap <buffer> <silent> K  :LspHover<CR>
    nnoremap <buffer> <silent> gr :LspReferences<CR>
    nnoremap <buffer> <silent> <leader>n :LspRename<CR>
    nnoremap <buffer> <silent> <leader>s :LspDocumentSymbol<CR>
    nnoremap <buffer> <silent> <leader>w :LspWorkspaceSymbol<CR>
endfunction

augroup SloxLspBuffer
    autocmd!
    autocmd User lsp_buffer_enabled call s:on_lsp_buffer_init()
augroup END
