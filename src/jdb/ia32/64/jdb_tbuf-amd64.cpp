INTERFACE [amd64 && jdb_logging]:

#define BEGIN_LOG_EVENT(name, sc, fmt)				\
  do								\
    {								\
      Unsigned8 __do_log__;					\
      asm volatile ("1:   movb $0,%0			\n\t"	\
		    ".pushsection \".debug.jdb.log_table\", \"aw?\"	\n\t"	\
		    "3:  .quad 2f			\n\t"	\
		    "    .quad 1b + 1			\n\t"	\
		    "    .quad %c[xfmt]			\n\t"	\
		    ".section \".rodata.log.str\"	\n\t"	\
		    "2:  .asciz "#name"			\n\t"	\
		    "    .asciz "#sc"			\n\t"	\
		    ".popsection			\n\t"	\
		    : "=b"(__do_log__)                          \
                    : [xfmt] "i"(&Tb_entry_formatter_t<fmt>::singleton) );   \
      if (__do_log__) [[unlikely]]				\
	{

