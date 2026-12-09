#pragma once
#include "config.h"
#include "mat.h"
#include <array>

namespace isp {
enum Blob { RAW, DPC, BLC, AAF, AWB, CNF, CFA, CCM, GC, CSC, NLM, BNF, EE, EDGE, FCS, HSC, BCC, COUNT };
struct Workspace {
    std::array<Mat, COUNT> tensors;
    std::vector<double> luma;
    Mat& operator[](Blob b) { return tensors[b]; }
};

using Forward = void (*)(const Config&, Workspace&);
struct Layer { const char* name; Blob output; Forward forward; };

namespace layer {
void dpc(const Config&, Workspace&);
void blc(const Config&, Workspace&);
void aaf(const Config&, Workspace&);
void awb(const Config&, Workspace&);
void cnf(const Config&, Workspace&);
void cfa(const Config&, Workspace&);
void ccm(const Config&, Workspace&);
void gc(const Config&, Workspace&);
void csc(const Config&, Workspace&);
void nlm(const Config&, Workspace&);
void bnf(const Config&, Workspace&);
void ee(const Config&, Workspace&);
void fcs(const Config&, Workspace&);
void hsc(const Config&, Workspace&);
void bcc(const Config&, Workspace&);
}
}
