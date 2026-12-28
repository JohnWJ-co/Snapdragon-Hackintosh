/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// espresso-plan: reads network paths from stdin, compiles each for the NPU without running it, prints the reason when it cannot.
#include <vector>
#include <string>
#include <iostream>
#include <chrono>
#import <Foundation/Foundation.h>
#include "../ane_bridge/X1EAneCore.hpp"
#include "../ane_bridge/X1EAneEspressoCpu.hpp"
#include "../ane_bridge/X1EAneEspressoCompiler.hpp"
using namespace x1e_ane;
int main(int c,char**v){std::string f;while(std::getline(std::cin,f)){f=f.substr(0,f.find(9));fflush(stdout);pid_t pid=fork();if(pid){int st;waitpid(pid,&st,0);if(!WIFEXITED(st)||WEXITSTATUS(st))printf("%s\tCRASH %d\n",f.c_str(),st);continue;}
 @autoreleasepool{alarm(120);NSString*q=resolve_espresso_net_path([NSURL fileURLWithPath:@(f.c_str())]);
 auto p=std::make_shared<EspressoCpuPlan>();p->net_path=q?q.UTF8String:f;p->orig_net_path=p->net_path;
 if(!p->rebuild("")){printf("%s\tAPPLE %s\n",f.c_str(),p->fail_reason.c_str());fflush(stdout);_exit(0);}
 p->input_surfaces.resize(p->inputs.size());p->output_surfaces.resize(p->outputs.size());
 std::shared_ptr<CompiledModelPlan> o;std::shared_ptr<EspressoDynamicPlan> d;std::string why;bool ok=compile_espresso_npu_from_plan(p,o,d,why);
 printf("%s\t%s\n",f.c_str(),ok?("OK layers="+std::to_string(d->layers.size())+" wt="+std::to_string(o->total_wt_bytes>>10)+"K").c_str():why.c_str());fflush(stdout);_exit(0);}}}
