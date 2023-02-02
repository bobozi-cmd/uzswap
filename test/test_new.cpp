#include <iostream>
#include <stdio.h>
using namespace std;

class CTest {
public:
  int a;
};
class CBest {
public:
  int b;
};

CTest *fun(CBest *pBest) {
  CTest *pTest = new CTest();
  pTest->a = pBest->b;
  return pTest;
}

int main(int argc, char *argv[]) {
  CBest *pBest = new CBest();
  CTest *pRes = fun(pBest);
  printf("new is ok\n");
  if (pBest != nullptr) {
    delete pBest;
  } else {
    printf("null\n");
  }
  if (pRes != nullptr)
    delete pRes;

  return 0;
}

// class A {
// public:
//   A() { cout << "A's constructor" << endl; }

//   ~A() { cout << "A's destructor" << endl; }

//   void show() { cout << "num:" << num << endl; }

// private:
//   int num;
// };

// int main() {
//   char mem[100];
//   mem[0] = 'A';
//   mem[1] = '\0';
//   mem[2] = '\0';
//   mem[3] = '\0';
//   cout << (void *)mem << endl;
//   A *p = new (mem) A;
//   cout << p << endl;
//   p->show();
//   p->~A();
// }