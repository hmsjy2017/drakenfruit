#define N(d) __ptrauth(2,1,d,"authenticates-null-values")
struct s{void*N(3) a; int x;};
struct big{char pad[200]; void*N(3) a;};
void z(struct s*s){*s=(struct s){0};}
void li(void(*f)(struct s*)){struct s l={.x=1};f(&l);}
void cp(struct s*a,struct s*b){a->a=b->a;}
void cps(struct s*a,struct s*b){*a=*b;}
int nn(struct s*s){return s->a!=0;}
void st(struct s*s,void*p){s->a=p;}
void null(struct s*s){s->a=0;}
void*__ptrauth(2,1,9) q; void plain(void){q=0;}
void cv(struct s*s){s->a=q;} void vc(struct s*s){q=s->a;}
void ze(void(*f)(struct s*)){struct s l={0};f(&l);}
void zem(void(*f)(struct s*)){struct s l={};f(&l);}
void zb(void(*f)(struct big*)){struct big l={.pad={1}};f(&l);}
