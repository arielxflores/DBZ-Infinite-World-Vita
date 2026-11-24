/* PC-only checks and logs inside the runtime's hot functions: IW_PC_DEBUG, defined on the PC except in the build that
   takes the PGO profile (-DIW_PGO_GEN). Clang matches a profile's record to a function by a hash of its control flow,
   so a function with an #ifndef PLATFORM_VITA check inside it had no profile on the Vita; with those checks under
   IW_PC_DEBUG the profiling build's function has the Vita's shape. (Code the PC needs to run stays in helpers whose
   call does not count in the hash.) */
#ifndef PC_DEBUG_H
#define PC_DEBUG_H
#if !defined(PLATFORM_VITA) && !defined(IW_PGO_GEN) && !defined(IW_NO_PC_DEBUG)   /* (IW_NO_PC_DEBUG: make armrep) */
#define IW_PC_DEBUG 1
#endif
#endif
