// A dll of HookManagerTest, twice: both are linked to the same address, with another function there
extern "C" __declspec(dllexport) int __cdecl Answer(int value)
{
   volatile int result = value;
   for (int i = 0; i < ANSWER; i++)
      result = result + 1;
   return result;
}
