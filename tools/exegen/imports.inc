# tools/exegen/imports.inc: the functions Trine executables import from KERNEL32.dll, in the import
# address table's order, listed once. imports.s lays the tables out from it, stub.s takes each one's offset in the
# table (I_name), and K calls one by its index here (the stub's service 7, CALL), writing each call site
# `li r1, N ; CALL Name`. Append; never reorder.
        .macro IMPORTS m
        \m GetStdHandle                   # 0
        \m WriteFile                      # 1
        \m ExitProcess                    # 2
        \m VirtualAlloc                   # 3
        \m ReadFile                       # 4
        \m GetLastError                   # 5
        \m GetCommandLineA                # 6
        \m QueryPerformanceCounter        # 7
        \m QueryPerformanceFrequency      # 8
        \m GetSystemTimePreciseAsFileTime # 9
        \m CreateFileW                    # 10: files
        \m GetFinalPathNameByHandleW      # 11
        \m GetFileAttributesW             # 12
        \m GetFileType                    # 13
        \m CloseHandle                    # 14
        \m GetFileSizeEx                  # 15
        \m FindFirstFileW                 # 16: listings
        \m FindNextFileW                  # 17
        \m FindClose                      # 18
        \m GetFileInformationByHandle     # 19
        \m GetTickCount64                 # 20: WAIT and WATCH
        \m PeekNamedPipe                  # 21
        \m GetConsoleMode                 # 22
        \m WaitForSingleObject            # 23
        \m WaitForMultipleObjects         # 24
        \m Sleep                          # 25
        \m CreateEventW                   # 26
        \m ResetEvent                     # 27
        \m ReadDirectoryChangesW          # 28
        \m GetOverlappedResult            # 29
        \m CancelIoEx                     # 30
        \m PeekConsoleInputW              # 31: a console's pending keys
        .endm
