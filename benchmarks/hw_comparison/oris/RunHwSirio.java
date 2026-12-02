import org.oristool.analyzer.Succession;
import org.oristool.analyzer.graph.SuccessionGraph;
import org.oristool.analyzer.policy.FIFOPolicy;
import org.oristool.analyzer.stop.IterationsNumberStopCriterion;
import org.oristool.models.pn.PetriStateFeature;
import org.oristool.models.pn.Priority;
import org.oristool.models.tpn.TimedAnalysis;
import org.oristool.models.tpn.TimedStateFeature;
import org.oristool.models.tpn.TimedTransitionFeature;
import org.oristool.petrinet.*;

public class RunHwSirio {
  private static PetriNet buildCase(
      Marking init, int commDelay, int fBcet, int fWcet, int aPrio, int fPrio) {
    PetriNet net = new PetriNet();
    Place aPer = net.addPlace("A_per");
    Place aReady = net.addPlace("A_ready");
    Place bReady = net.addPlace("B_ready");
    Place fReady = net.addPlace("F_ready");
    Place fDone = net.addPlace("F_done");

    Transition aFire = net.addTransition("A_fire");
    aFire.addFeature(new TimedTransitionFeature("20", "20"));
    net.addPrecondition(aPer, aFire);
    net.addPostcondition(aFire, aPer);
    net.addPostcondition(aFire, aReady);

    Transition aExec = net.addTransition("A_exec");
    aExec.addFeature(new TimedTransitionFeature("4", "6"));
    aExec.addFeature(new Priority(aPrio));
    net.addPrecondition(aReady, aExec);

    if (commDelay > 0) {
      Place aToBBuf = net.addPlace("A_to_B_buf");
      net.addPostcondition(aExec, aToBBuf);
      Transition aToB = net.addTransition("A_to_B");
      aToB.addFeature(new TimedTransitionFeature(
          Integer.toString(commDelay), Integer.toString(commDelay)));
      net.addPrecondition(aToBBuf, aToB);
      net.addPostcondition(aToB, bReady);
    } else {
      net.addPostcondition(aExec, bReady);
    }

    Transition bExec = net.addTransition("B_exec");
    bExec.addFeature(new TimedTransitionFeature("2", "3"));
    bExec.addFeature(new Priority(98));
    net.addPrecondition(bReady, bExec);

    Transition fExec = net.addTransition("F_exec");
    fExec.addFeature(new TimedTransitionFeature(
        Integer.toString(fBcet), Integer.toString(fWcet)));
    fExec.addFeature(new Priority(fPrio));
    net.addPrecondition(fReady, fExec);
    net.addPostcondition(fExec, fDone);

    // Highest priority B inhibits both A and F; between A and F, lower waits for higher.
    net.addInhibitorArc(bReady, aExec);
    net.addInhibitorArc(bReady, fExec);
    if (aPrio > fPrio) {
      net.addInhibitorArc(aReady, fExec);
    } else {
      net.addInhibitorArc(fReady, aExec);
    }

    init.setTokens(aPer, 1);
    init.setTokens(aReady, 1);
    init.setTokens(fReady, 1);
    return net;
  }

  private static void runCase(
      String name, int commDelay, int fBcet, int fWcet, int aPrio, int fPrio) {
    Marking initFinite = new Marking();
    PetriNet netFinite = buildCase(initFinite, commDelay, fBcet, fWcet, aPrio, fPrio);
    long t0 = System.nanoTime();
    TimedAnalysis finiteAnalysis = TimedAnalysis.builder()
        .includeAge(false)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(200))
        .build();
    SuccessionGraph sgFinite = finiteAnalysis.compute(netFinite, initFinite);
    long finiteMs = (System.nanoTime() - t0) / 1_000_000L;

    Marking initAge = new Marking();
    PetriNet netAge = buildCase(initAge, commDelay, fBcet, fWcet, aPrio, fPrio);
    long t1 = System.nanoTime();
    TimedAnalysis ageAnalysis = TimedAnalysis.builder()
        .includeAge(true)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(25))
        .build();
    SuccessionGraph sgAge = ageAnalysis.compute(netAge, initAge);
    long ageMs = (System.nanoTime() - t1) / 1_000_000L;

    System.out.println("=== CASE " + name + " ===");
    System.out.println("  FiniteSCG: states=" + sgFinite.getNodes().size()
        + ", transitions=" + sgFinite.getSuccessions().size()
        + ", time_ms=" + finiteMs);
    System.out.println("  AgeSCG (iter<=25): states=" + sgAge.getNodes().size()
        + ", transitions=" + sgAge.getSuccessions().size()
        + ", time_ms=" + ageMs);
    boolean fCompleted = false;
    for (Succession s : sgAge.getSuccessions()) {
      String ev = s.getEvent().getName();
      if ("F_exec".equals(ev) || "A_exec".equals(ev)) {
        TimedStateFeature tsf = s.getChild().getFeature(TimedStateFeature.class);
        String dom = tsf != null ? tsf.getDomain().toString().replace("\r", "").replace("\n", "; ") : "?";
        if ("F_exec".equals(ev)) {
          fCompleted = true;
          System.out.println("  F_exec domain: " + dom);
        } else {
          System.out.println("  A_exec domain: " + dom);
        }
      }
    }
    if (!fCompleted) {
      System.out.println("  F_exec never guaranteed/reached within iter<=25 (starvation / unbounded delay).");
    }
  }

  public static void main(String[] args) {
    String target = args.length > 0 ? args[0] : "all";
    if ("all".equals(target) || "hw_zero_comm".equals(target)) {
      runCase("hw_zero_comm", 0, 2, 10, 97, 96);
    }
    if ("all".equals(target) || "hw".equals(target)) {
      runCase("hw", 1, 2, 10, 97, 96);
    }
    if ("all".equals(target) || "hw_comm2".equals(target)) {
      runCase("hw_comm2", 2, 2, 10, 97, 96);
    }
    if ("all".equals(target) || "hw_multi_preempt".equals(target)) {
      runCase("hw_multi_preempt", 1, 12, 14, 97, 96);
    }
    if ("all".equals(target) || "hw_prio_swap".equals(target)) {
      runCase("hw_prio_swap", 1, 2, 10, 96, 97);
    }
  }
}
