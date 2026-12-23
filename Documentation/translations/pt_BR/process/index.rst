.. SPDX-License-Identifier: GPL-2.0

.. raw:: latex

	\renewcommand\thesection*
	\renewcommand\thesubsection*

===============================================
Trabalhando com a comunidade de desenvolvimento
===============================================

Então você quer ser um desenvolvedor do kernel Linux? Bem-vindo! Embora haja
muito a aprender sobre o kernel em um sentido técnico, também é importante
aprender como nossa comunidade funciona. A leitura desses documentos tornará
muito mais fácil para você ter suas alterações integradas com um mínimo de
problemas.

Uma introdução sobre como funciona o desenvolvimento do kernel
--------------------------------------------------------------

Leia estes documentos primeiro: entender este material facilitará
sua entrada na comunidade do kernel.

.. toctree::
   :maxdepth: 1

   howto
   development-process
   submitting-patches
   submit-checklist

Ferramentas e guias técnicos para desenvolvedores do kernel
-----------------------------------------------------------

Esta é uma coleção de material com o qual os desenvolvedores do kernel
devem estar familiarizados.

.. toctree::
   :maxdepth: 1

   changes
   programming-language
   coding-style
   maintainer-pgp-guide
   email-clients
   applying-patches
   backporting
   adding-syscalls
   volatile-considered-harmful
   botching-up-ioctls

Guias de políticas e declarações de desenvolvedores
---------------------------------------------------

Estas são as regras pelas quais tentamos viver na comunidade do kernel
(e além).

.. toctree::
   :maxdepth: 1

   license-rules
   code-of-conduct
   code-of-conduct-interpretation
   contribution-maturity-model
   kernel-enforcement-statement
   kernel-driver-statement
   stable-api-nonsense
   management-style
   researcher-guidelines
   coding-assistants
   maintainer-tip
   conclave

Lidando com bugs
----------------

Bugs são uma realidade; é importante lidarmos com eles de forma correta.
Os documentos abaixo detalham políticas e conselhos em relação ao
gerenciamento de bugs e vulnerabilidades.

.. toctree::
   :maxdepth: 1

   debugging/index
   security-bugs
   embargoed-hardware-issues
   cve

Informações para mantenedores
-----------------------------

Como encontrar as pessoas que aceitarão seus patches e manuais úteis para os
mantenedores de subsistemas.

.. toctree::
   :maxdepth: 1

   maintainer-handbooks
   maintainer-netdev
   maintainer-soc
   maintainer-soc-clean-dts
   maintainer-kvm-x86
   maintainer-devicetree

Outros materiais
----------------

Aqui estão alguns outros guias para a comunidade que são de interesse para
a maioria dos desenvolvedores:

.. toctree::
   :maxdepth: 1

   kernel-docs
   deprecated
