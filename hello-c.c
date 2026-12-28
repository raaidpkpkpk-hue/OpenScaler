#include <windows.h>
int WINAPI WinMain(HINSTANCE h,HINSTANCE p,LPSTR c,int s){
  MessageBoxW(NULL,L"Hello from C! If you see this, plain Windows exes run on your PC.",L"OpenScaler hello test (C)",MB_ICONINFORMATION);
  return 0;
}
